//
// PrinterFileSystemFtp.cpp
//
// LAN-mode direct-FTPS transport for PrinterFileSystem. These member functions
// implement the same operations as the proprietary tunnel path (list / download
// / delete / upload / thumbnail) but talk raw FTPS to the printer's SD card via
// BambuFtp, so the "Storage" tab works on a Bambu P1S in LAN-only mode.
//
// Design:
//   * SetUrl("ftps://bblp:<code>@<ip>:990/") makes Reconnect() take the FTP path
//     (ParseFtpUrl + FtpConnect) instead of opening the tunnel.
//   * The existing recv thread runs FtpServiceLoop() instead of the tunnel read
//     loop. Blocking network IO happens inside queued jobs (m_ftp_tasks) on that
//     thread; all file-list / event updates are marshalled back to the UI thread
//     via PostCallback(), exactly like the tunnel callbacks.
//   * All the higher-level machinery (grouping, selection, the download queue
//     driven by FF_DOWNLOAD, the delete queue driven by FF_DELETED, status
//     events) is reused unchanged.
//
// Thumbnails: model files keep the generic icon for now (see FtpUpdateFocusThumbnail2);
// extracting the embedded .3mf thumbnail over FTP is a documented follow-up.
//

#include "PrinterFileSystem.h"
#include "BambuFtp.hpp"

#include "slic3r/GUI/I18N.hpp"
#include "../BitmapCache.hpp"

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/log/trivial.hpp>
#include <boost/date_time/posix_time/posix_time.hpp>

#include <algorithm>

using Slic3r::GUI::BambuFtp;

namespace {

// Per-FileType directory + extension mapping on the Bambu SD card.
struct TypeMap { const char* dir; std::vector<std::string> exts; };

TypeMap ftp_type_map(int file_type)
{
    switch (file_type) {
    case PrinterFileSystem::F_TIMELAPSE:
        return { "/timelapse/", { ".mp4", ".avi", ".mov" } };
    case PrinterFileSystem::F_VIDEO:
        return { "/video/", { ".mp4", ".avi", ".mov" } };
    case PrinterFileSystem::F_MODEL:
    default:
        // Sliced print files live at the SD root on the P1/A1 series.
        return { "/", { ".3mf", ".gcode" } };
    }
}

bool has_ext(const std::string& name, const std::vector<std::string>& exts)
{
    std::string lower = boost::algorithm::to_lower_copy(name);
    for (auto& e : exts)
        if (lower.size() >= e.size() && lower.compare(lower.size() - e.size(), e.size(), e) == 0)
            return true;
    return false;
}

wxBitmap ftp_default_thumbnail()
{
    static wxBitmap bmp;
    if (!bmp.IsOk()) {
        bmp = *Slic3r::GUI::BitmapCache().load_svg("printer_file", 0, 0);
#ifdef __APPLE__
        if (bmp.IsOk()) bmp = wxBitmap(bmp.ConvertToImage(), -1, 1);
#endif
    }
    return bmp;
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

// Parse "ftps://[user[:pass]@]host[:port][/]". Returns true and configures the
// FTPS client when the url is an ftps:// url; otherwise clears FTP mode.
bool PrinterFileSystem::ParseFtpUrl(std::string const &url)
{
    const std::string scheme = "ftps://";
    if (url.size() < scheme.size() || url.compare(0, scheme.size(), scheme) != 0) {
        m_ftp = false;
        return false;
    }

    std::string rest = url.substr(scheme.size());
    // strip path / trailing slash
    auto slash = rest.find('/');
    if (slash != std::string::npos)
        rest = rest.substr(0, slash);

    std::string user = "bblp";
    std::string pass;
    auto at = rest.rfind('@');
    if (at != std::string::npos) {
        std::string userinfo = rest.substr(0, at);
        rest = rest.substr(at + 1);
        auto colon = userinfo.find(':');
        if (colon != std::string::npos) {
            user = userinfo.substr(0, colon);
            pass = userinfo.substr(colon + 1);
        } else {
            user = userinfo;
        }
    }

    std::string host = rest;
    int port = 990;
    auto colon = rest.rfind(':');
    if (colon != std::string::npos) {
        host = rest.substr(0, colon);
        port = atoi(rest.substr(colon + 1).c_str());
        if (port <= 0) port = 990;
    }

    if (host.empty() || pass.empty()) {
        BOOST_LOG_TRIVIAL(warning) << "PrinterFileSystem: malformed ftps url";
        m_ftp = false;
        return false;
    }

    if (!m_ftp_client)
        m_ftp_client = std::make_shared<BambuFtp>();
    m_ftp_client->Configure(host, pass, port);
    (void) user; // Bambu always uses "bblp"; kept for completeness
    m_ftp = true;
    return true;
}

bool PrinterFileSystem::FtpConnect()
{
    if (!m_ftp_client) return false;
    int rc = m_ftp_client->Test();
    if (rc != BambuFtp::OK)
        BOOST_LOG_TRIVIAL(warning) << "PrinterFileSystem: FTPS connect failed: " << m_ftp_client->LastError();
    return rc == BambuFtp::OK;
}

std::string PrinterFileSystem::FtpRemotePath(File const &file) const
{
    // File::path holds the full SD-relative path; fall back to /name at root.
    if (!file.path.empty()) return file.path;
    return std::string("/") + file.name;
}

// ---------------------------------------------------------------------------
// Service loop: runs queued blocking jobs on the recv thread.
// ---------------------------------------------------------------------------

void PrinterFileSystem::FtpServiceLoop(boost::unique_lock<boost::mutex> &l)
{
    while (!m_stopped && m_ftp_connected && m_session.owner) {
        if (!m_ftp_tasks.empty()) {
            auto job = std::move(m_ftp_tasks.front());
            m_ftp_tasks.pop_front();
            m_ftp_busy = true;
            l.unlock();
            try {
                job();
            } catch (std::exception &e) {
                BOOST_LOG_TRIVIAL(error) << "PrinterFileSystem FTP job exception: " << e.what();
            } catch (...) {
                BOOST_LOG_TRIVIAL(error) << "PrinterFileSystem FTP job exception";
            }
            l.lock();
            m_ftp_busy = false;
            continue;
        }
        m_cond.timed_wait(l, boost::posix_time::milliseconds(500));
    }
}

// ---------------------------------------------------------------------------
// List
// ---------------------------------------------------------------------------

void PrinterFileSystem::FtpListAllFiles()
{
    int  type = m_file_type;
    auto map  = ftp_type_map(type);
    std::string dir  = map.dir;
    auto        exts = map.exts;

    boost::unique_lock l(m_mutex);
    m_ftp_tasks.push_back([this, type, dir, exts] {
        auto out = std::make_shared<FileList>();
        std::vector<BambuFtp::Entry> entries;
        int rc = m_ftp_client->List(dir, entries);
        if (rc == BambuFtp::OK) {
            for (auto &e : entries) {
                if (e.is_dir) continue;
                if (!exts.empty() && !has_ext(e.name, exts)) continue;
                File f;
                f.name = e.name;
                f.path = e.path;          // full SD-relative path
                f.time = e.time;
                f.size = e.size;
                f.flags = 0;
                out->push_back(std::move(f));
            }
        }
        PostCallback([this, type, out, rc] {
            if (type != m_file_type) return;
            if (rc != BambuFtp::OK) {
                m_last_error = rc;
                m_status = Status::Failed;
                m_file_list.clear();
                BuildGroups();
                UpdateGroupSelect();
                SendChangedEvent(EVT_STATUS_CHANGED, m_status, "", rc);
                SendChangedEvent(EVT_FILE_CHANGED);
                return;
            }
            // Preserve thumbnails / download state for files that still exist.
            FileList merged = std::move(*out);
            for (auto &nf : merged) {
                nf.thumbnail = ftp_default_thumbnail();
                for (auto &of : m_file_list) {
                    if (of.path == nf.path && of.name == nf.name) {
                        nf.flags      = of.flags;
                        nf.thumbnail  = of.thumbnail.IsOk() ? of.thumbnail : nf.thumbnail;
                        nf.download   = of.download;
                        nf.local_path = of.local_path;
                        nf.metadata   = of.metadata;
                        break;
                    }
                }
            }
            std::sort(merged.begin(), merged.end());
            m_file_list.swap(merged);
            BuildGroups();
            UpdateGroupSelect();
            m_last_error = 0;
            m_status = Status::ListReady;
            SendChangedEvent(EVT_STATUS_CHANGED, m_status);
            SendChangedEvent(EVT_FILE_CHANGED);
            if ((m_task_flags & FF_DOWNLOAD) == 0)
                DownloadNextFile();
        });
    });
    m_cond.notify_all();
}

// ---------------------------------------------------------------------------
// Download (driven by FF_DOWNLOAD, one file at a time, mirrors DownloadNextFile)
// ---------------------------------------------------------------------------

void PrinterFileSystem::FtpDownloadNextFile()
{
    size_t index = size_t(-1);
    for (size_t i = 0; i < m_file_list.size(); ++i) {
        if (m_file_list[i].IsDownload() && m_file_list[i].DownloadProgress() == -1) {
            index = i;
            break;
        }
    }
    m_task_flags &= ~FF_DOWNLOAD;
    if (index >= m_file_list.size())
        return;

    auto &file = m_file_list[index];
    std::shared_ptr<Download> download(file.download);
    download->index = index;
    download->name  = file.name;
    download->path  = file.path;
    std::string remote = FtpRemotePath(file);
    std::string local  = download->local_path;
    SendChangedEvent(EVT_DOWNLOAD, index, file.name);
    m_task_flags |= FF_DOWNLOAD;

    auto type = std::make_pair(m_file_type, m_file_storage);

    boost::unique_lock l(m_mutex);
    m_ftp_tasks.push_back([this, download, remote, local, type] {
        boost::filesystem::ofstream ofs;
        ofs.open(boost::filesystem::path(local), std::ios::binary);
        if (!ofs) {
            download->error = "Cannot open local file";
            PostCallback([this, download, type] { FtpFinishDownload(download, type, BambuFtp::ERR_OPEN); });
            return;
        }
        // Throttled progress -> UI thread.
        int last_pct = -1;
        auto progress = [this, download, &last_pct](std::uint64_t done, std::uint64_t total) -> bool {
            int pct = total ? int(done * 100 / total) : 0;
            if (pct != last_pct) {
                last_pct = pct;
                download->size = (wxInt64) done;
                download->total = (wxInt64) total;
                PostCallback([this, download, pct] {
                    download->progress = pct;
                    SendChangedEvent(EVT_DOWNLOAD, download->index, download->name);
                });
            }
            return true; // continue
        };
        int rc = m_ftp_client->Download(remote, ofs, progress);
        ofs.close();
        if (rc != BambuFtp::OK) {
            download->error = m_ftp_client->LastError();
            boost::system::error_code ec;
            boost::filesystem::remove(boost::filesystem::path(local), ec);
        }
        PostCallback([this, download, type, rc] { FtpFinishDownload(download, type, rc); });
    });
    m_cond.notify_all();
}

// Helper to finalize a download on the UI thread (declared inline below).
void PrinterFileSystem::FtpFinishDownload(std::shared_ptr<Download> download,
                                          std::pair<FileType, std::string> type, int rc)
{
    if (download->index != size_t(-1)) {
        auto file_index = FindFile(type, download->index,
                                   download->path.empty() ? download->name : download->path,
                                   !download->path.empty());
        download->index = file_index.second;
        if (download->index != size_t(-1)) {
            auto &file = file_index.first[download->index];
            if (rc == BambuFtp::OK)
                file.download.reset(), file.local_path = download->local_path;
            else
                file.download.reset();
            if (&file_index.first == &m_file_list)
                SendChangedEvent(EVT_DOWNLOAD, download->index,
                                 rc == BambuFtp::OK ? file.local_path : download->error, rc);
        }
    }
    DownloadNextFile();
}

// ---------------------------------------------------------------------------
// Delete (driven by FF_DELETED, mirrors DeleteFilesContinue)
// ---------------------------------------------------------------------------

void PrinterFileSystem::FtpDeleteFilesContinue()
{
    std::vector<size_t>      indexes;
    std::vector<std::string> paths;   // remote paths to delete
    std::vector<std::string> keys;    // bookkeeping key (path)
    for (size_t i = 0; i < m_file_list.size(); ++i) {
        auto &file = m_file_list[i];
        if ((file.flags & FF_DELETED) && !file.name.empty()) {
            indexes.push_back(i);
            paths.push_back(FtpRemotePath(file));
            keys.push_back(file.path.empty() ? file.name : file.path);
            if (paths.size() >= 32) break;
        }
    }
    m_task_flags &= ~FF_DELETED;
    if (paths.empty())
        return;
    m_task_flags |= FF_DELETED;

    auto type   = std::make_pair(m_file_type, m_file_storage);
    bool bypath = !m_file_list.empty() && !m_file_list.front().path.empty();

    boost::unique_lock l(m_mutex);
    m_ftp_tasks.push_back([this, indexes, paths, keys, type, bypath] {
        for (auto &p : paths)
            m_ftp_client->Delete(p); // best-effort; SD removal is idempotent
        PostCallback([this, indexes, keys, type, bypath] {
            for (size_t i = indexes.size() - 1; i != size_t(-1); --i)
                FileRemoved(type, indexes[i], keys[i], bypath);
            SendChangedEvent(EVT_FILE_CHANGED, indexes.size());
            DeleteFilesContinue();
        });
    });
    m_cond.notify_all();
}

// ---------------------------------------------------------------------------
// Thumbnails
// ---------------------------------------------------------------------------

void PrinterFileSystem::FtpUpdateFocusThumbnail2(std::shared_ptr<std::vector<File>> files, int /*type*/)
{
    // For now keep the generic file icon and just clear the "needs thumbnail"
    // state so the grid does not keep retrying. Extracting the embedded .3mf
    // thumbnail over FTP (download-to-memory + ParseThumbnail) is a follow-up.
    auto type = std::make_pair(m_file_type, m_file_storage);
    for (auto &f : *files) {
        auto fi = FindFile(type, 0, f.path.empty() ? f.name : f.path, !f.path.empty());
        if (fi.second != size_t(-1)) {
            auto &file = fi.first[fi.second];
            file.flags |= FF_THUMNAIL;
            if (!file.thumbnail.IsOk())
                file.thumbnail = ftp_default_thumbnail();
        }
    }
    m_task_flags &= ~FF_THUMNAIL;
    SendChangedEvent(EVT_THUMBNAIL, files->size());
}

// ---------------------------------------------------------------------------
// Upload
// ---------------------------------------------------------------------------

int PrinterFileSystem::FtpUploadFileTask(std::shared_ptr<UploadFile> upload_file, std::string & /*msg*/)
{
    if (!upload_file || !m_ftp_client) return SEND_ERR;

    boost::filesystem::path path(upload_file->path);
    boost::system::error_code ec;
    std::uint64_t size = (std::uint64_t) boost::filesystem::file_size(path, ec);
    if (ec) {
        PostCallback([this] {
            SendChangedEvent(EVT_UPLOAD_CHANGED, FF_UPLOADCANCEL,
                             _L("Failed to read file, please try again.").ToStdString(), FILE_OPEN_ERR);
        });
        return FILE_OPEN_ERR;
    }

    boost::filesystem::ifstream ifs;
    ifs.open(path, std::ios::binary);
    if (!ifs) {
        PostCallback([this] {
            SendChangedEvent(EVT_UPLOAD_CHANGED, FF_UPLOADCANCEL,
                             _L("Failed to read file, please try again.").ToStdString(), FILE_OPEN_ERR);
        });
        return FILE_OPEN_ERR;
    }

    // Destination: SD root + chosen name (matches the tunnel upload semantics).
    std::string remote = "/" + upload_file->name;

    int last_pct = -1;
    auto progress = [this, &last_pct](std::uint64_t done, std::uint64_t total) -> bool {
        int pct = total ? int(done * 100 / total) : 0;
        if (pct != last_pct) {
            last_pct = pct;
            PostCallback([this, pct] { SendChangedEvent(EVT_UPLOADING, pct); });
        }
        return true;
    };

    int rc = m_ftp_client->Upload(ifs, size, remote, progress);
    ifs.close();

    if (rc == BambuFtp::OK) {
        PostCallback([this] {
            SendChangedEvent(EVT_UPLOADING, 100);
            SendChangedEvent(EVT_UPLOAD_CHANGED, FF_UPLOADDONE);
        });
    } else {
        std::string err = m_ftp_client->LastError();
        PostCallback([this, err] {
            SendChangedEvent(EVT_UPLOAD_CHANGED, FF_UPLOADCANCEL, err, SEND_ERR);
        });
    }
    PostCallback([this] { if (m_upload_file) m_upload_file.reset(); });
    return rc == BambuFtp::OK ? SUCCESS : SEND_ERR;
}
