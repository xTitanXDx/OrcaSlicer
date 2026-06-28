#ifndef slic3r_GUI_BambuFtp_h_
#define slic3r_GUI_BambuFtp_h_

//
// BambuFtp - direct FTPS access to a Bambu Lab printer's SD card in LAN mode.
//
// Bambu printers (P1/X1/A1) expose the storage (SD card) over *implicit* FTPS
// on port 990 when LAN mode is enabled. Credentials are:
//     user     = "bblp"
//     password = the printer's LAN Access Code
// The TLS certificate is self-signed, so verification must be disabled, and the
// data connection reuses the control connection's TLS session (handled natively
// by libcurl when built against OpenSSL).
//
// This mirrors the connection used by the tfyre "bambu-web" print-farm manager
// (com.tfyre.ftp.BambuFtp / FTPSClientProvider with a trust-all SSL context),
// but is implemented on top of the libcurl that OrcaSlicer already bundles, so
// no extra TLS workaround is required.
//
// It is used as an alternative transport for PrinterFileSystem so the "Storage"
// tab works on printers (notably the P1S) whose tunnelled file service is not
// available in LAN-only mode.
//

#include <string>
#include <vector>
#include <functional>
#include <cstdint>
#include <ctime>
#include <iosfwd>

namespace Slic3r { namespace GUI {

class BambuFtp
{
public:
    // Result codes intentionally overlap with PrinterFileSystem's error enum so
    // the integration layer can forward them directly to the UI.
    enum Result {
        OK            = 0,
        ERR_CONNECT   = 3,   // PrinterFileSystem::ERROR_PIPE
        ERR_CANCEL    = 4,   // PrinterFileSystem::ERROR_CANCEL
        ERR_NO_FILE   = 10,  // PrinterFileSystem::FILE_NO_EXIST
        ERR_OPEN      = 13,  // PrinterFileSystem::FILE_OPEN_ERR
        ERR_IO        = 14,  // PrinterFileSystem::FILE_READ_WRITE_ERR
        ERR_UNKNOWN   = 3
    };

    struct Entry {
        std::string   name;        // file/dir name (no path)
        std::string   path;        // full path relative to SD root, e.g. "/timelapse/x.mp4"
        std::uint64_t size = 0;
        std::time_t   time = 0;    // mtime if reported by the server (MDTM), else 0
        bool          is_dir = false;
    };

    // done, total -> return false to abort the transfer.
    using ProgressFn = std::function<bool(std::uint64_t done, std::uint64_t total)>;

    BambuFtp() = default;

    // host = printer IP (e.g. "192.168.0.113"), access_code = LAN access code.
    // port defaults to the Bambu implicit-FTPS port (990).
    void Configure(const std::string& host, const std::string& access_code, int port = 990);

    bool IsConfigured() const { return !m_host.empty() && !m_access_code.empty(); }

    // Lightweight connectivity probe (lists the root). Returns OK or an ERR_*.
    int Test();

    // List a directory. path is relative to the SD root ("/" or "" = root).
    // "." and ".." are filtered out; sub-directories are reported via is_dir.
    int List(const std::string& path, std::vector<Entry>& out);

    // Download remote_path into an already-open binary output stream.
    int Download(const std::string& remote_path, std::ostream& os, const ProgressFn& progress = nullptr);

    // Download a (small) remote file fully into memory - used for thumbnails.
    int DownloadToMemory(const std::string& remote_path, std::vector<char>& out, const ProgressFn& progress = nullptr);

    // Upload an open binary input stream of known size to remote_path.
    int Upload(std::istream& is, std::uint64_t size, const std::string& remote_path, const ProgressFn& progress = nullptr);

    // Delete a single remote file.
    int Delete(const std::string& remote_path);

    const std::string& LastError() const { return m_last_error; }

private:
    std::string BuildUrl(const std::string& remote_path, bool is_dir) const;

    std::string m_host;
    std::string m_access_code;
    int         m_port = 990;
    std::string m_last_error;
};

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_BambuFtp_h_
