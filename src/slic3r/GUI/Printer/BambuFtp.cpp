#include "BambuFtp.hpp"

#include <curl/curl.h>

#include <ostream>
#include <istream>
#include <sstream>
#include <cstring>
#include <algorithm>

namespace Slic3r { namespace GUI {

namespace {

// ---- small helpers --------------------------------------------------------

// Normalize a remote path to start with '/' and not contain duplicate slashes.
std::string normalize_path(const std::string& in)
{
    std::string p = in;
    if (p.empty() || p == "/") return "/";
    if (p.front() != '/') p.insert(p.begin(), '/');
    // collapse "//"
    std::string out;
    out.reserve(p.size());
    bool prev_slash = false;
    for (char c : p) {
        if (c == '/') {
            if (prev_slash) continue;
            prev_slash = true;
        } else {
            prev_slash = false;
        }
        out.push_back(c);
    }
    return out;
}

// URL-escape each path segment individually (keeps the '/' separators).
std::string escape_path(CURL* curl, const std::string& path)
{
    std::string out;
    std::string seg;
    auto flush = [&](bool add_slash) {
        if (!seg.empty()) {
            char* e = curl_easy_escape(curl, seg.c_str(), (int) seg.size());
            if (e) { out += e; curl_free(e); }
            seg.clear();
        }
        if (add_slash) out += '/';
    };
    for (char c : path) {
        if (c == '/') flush(true);
        else seg.push_back(c);
    }
    flush(false);
    return out;
}

size_t write_to_ostream(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    auto* os = static_cast<std::ostream*>(userdata);
    size_t n = size * nmemb;
    os->write(ptr, (std::streamsize) n);
    return os->good() ? n : 0;
}

size_t write_to_vector(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    auto* v = static_cast<std::vector<char>*>(userdata);
    size_t n = size * nmemb;
    v->insert(v->end(), ptr, ptr + n);
    return n;
}

size_t read_from_istream(char* buffer, size_t size, size_t nitems, void* userdata)
{
    auto* is = static_cast<std::istream*>(userdata);
    is->read(buffer, (std::streamsize)(size * nitems));
    return (size_t) is->gcount();
}

struct ProgressCtx {
    const BambuFtp::ProgressFn* fn;
};

int xferinfo_cb(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
    auto* ctx = static_cast<ProgressCtx*>(clientp);
    if (!ctx || !ctx->fn || !*ctx->fn) return 0;
    std::uint64_t done  = (std::uint64_t)(dlnow + ulnow);
    std::uint64_t total = (std::uint64_t)(dltotal + ultotal);
    // returning non-zero aborts the transfer
    return (*ctx->fn)(done, total) ? 0 : 1;
}

// Wildcard listing callback: invoked once per directory entry.
long file_is_dir(const struct curl_fileinfo* fi)
{
    return fi->filetype == CURLFILETYPE_DIRECTORY;
}

long chunk_begin_cb(const void* transfer_info, void* ptr, int /*remains*/)
{
    auto* fi  = static_cast<const struct curl_fileinfo*>(transfer_info);
    auto* out = static_cast<std::vector<BambuFtp::Entry>*>(ptr);

    const char* name = fi->filename ? fi->filename : "";
    if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0)
        return CURL_CHUNK_BGN_FUNC_SKIP;

    BambuFtp::Entry e;
    e.name   = name;
    e.is_dir = file_is_dir(fi);
    e.size   = (fi->flags & CURLFINFOFLAG_KNOWN_SIZE) ? (std::uint64_t) fi->size : 0;
    e.time   = (fi->flags & CURLFINFOFLAG_KNOWN_TIME) ? (std::time_t) fi->time : 0;
    out->push_back(std::move(e));
    return CURL_CHUNK_BGN_FUNC_SKIP; // we only want metadata, not the file body
}

// Discard sink used while wildcard-listing.
size_t discard_cb(char*, size_t size, size_t nmemb, void*) { return size * nmemb; }

} // anonymous namespace

// ---------------------------------------------------------------------------

void BambuFtp::Configure(const std::string& host, const std::string& access_code, int port)
{
    m_host        = host;
    m_access_code = access_code;
    m_port        = port > 0 ? port : 990;
}

std::string BambuFtp::BuildUrl(const std::string& remote_path, bool is_dir) const
{
    std::ostringstream ss;
    ss << "ftps://" << m_host << ':' << m_port;
    std::string p = normalize_path(remote_path);
    // escaping happens by the caller (needs a CURL* handle); here we keep raw.
    ss << p;
    if (is_dir && (p.empty() || p.back() != '/'))
        ss << '/';
    return ss.str();
}

// Apply the common Bambu-FTPS options (implicit TLS, trust-all, PASV).
static void apply_common_opts(CURL* curl, const std::string& user, const std::string& pass)
{
    curl_easy_setopt(curl, CURLOPT_USERNAME, user.c_str());
    curl_easy_setopt(curl, CURLOPT_PASSWORD, pass.c_str());

    // Implicit FTPS is selected by the ftps:// scheme; require TLS on control+data.
    curl_easy_setopt(curl, CURLOPT_USE_SSL, (long) CURLUSESSL_ALL);

    // Bambu uses a self-signed certificate -> trust-all (matches the Farmer's
    // NoopTrustSocketFactory).
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, (long) CURL_SSLVERSION_TLSv1_2);

    // The printer's PASV reply often advertises an unusable IP; reuse the
    // control-channel host and avoid EPSV which the firmware rejects.
    curl_easy_setopt(curl, CURLOPT_FTP_USE_EPSV, 0L);
    curl_easy_setopt(curl, CURLOPT_FTP_SKIP_PASV_IP, 1L);

    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_FTP_RESPONSE_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
}

static int map_curl_error(CURLcode rc)
{
    switch (rc) {
        case CURLE_OK:                       return BambuFtp::OK;
        case CURLE_REMOTE_FILE_NOT_FOUND:    return BambuFtp::ERR_NO_FILE;
        case CURLE_ABORTED_BY_CALLBACK:      return BambuFtp::ERR_CANCEL;
        case CURLE_LOGIN_DENIED:
        case CURLE_COULDNT_CONNECT:
        case CURLE_OPERATION_TIMEDOUT:
        case CURLE_SSL_CONNECT_ERROR:        return BambuFtp::ERR_CONNECT;
        default:                             return BambuFtp::ERR_UNKNOWN;
    }
}

int BambuFtp::List(const std::string& path, std::vector<Entry>& out)
{
    out.clear();
    if (!IsConfigured()) { m_last_error = "FTP not configured"; return ERR_CONNECT; }

    CURL* curl = curl_easy_init();
    if (!curl) { m_last_error = "curl init failed"; return ERR_CONNECT; }

    std::string base = normalize_path(path);
    if (base.empty() || base.back() != '/') base += '/';
    std::string url = "ftps://" + m_host + ":" + std::to_string(m_port) + escape_path(curl, base) + "*";

    apply_common_opts(curl, "bblp", m_access_code);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WILDCARDMATCH, 1L);
    curl_easy_setopt(curl, CURLOPT_CHUNK_BGN_FUNCTION, chunk_begin_cb);
    curl_easy_setopt(curl, CURLOPT_CHUNK_DATA, &out);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard_cb);

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

    CURLcode rc = curl_easy_perform(curl);
    m_last_error = errbuf[0] ? errbuf : (rc == CURLE_OK ? "" : curl_easy_strerror(rc));

    // Fill in full paths now that we know the base.
    for (auto& e : out)
        e.path = base + e.name;

    curl_easy_cleanup(curl);
    return map_curl_error(rc);
}

int BambuFtp::Test()
{
    std::vector<Entry> tmp;
    return List("/", tmp);
}

int BambuFtp::Download(const std::string& remote_path, std::ostream& os, const ProgressFn& progress)
{
    if (!IsConfigured()) { m_last_error = "FTP not configured"; return ERR_CONNECT; }

    CURL* curl = curl_easy_init();
    if (!curl) { m_last_error = "curl init failed"; return ERR_CONNECT; }

    std::string url = "ftps://" + m_host + ":" + std::to_string(m_port) + escape_path(curl, normalize_path(remote_path));

    apply_common_opts(curl, "bblp", m_access_code);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_ostream);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &os);

    ProgressCtx pctx{ &progress };
    if (progress) {
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferinfo_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &pctx);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    }

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

    CURLcode rc = curl_easy_perform(curl);
    m_last_error = errbuf[0] ? errbuf : (rc == CURLE_OK ? "" : curl_easy_strerror(rc));
    curl_easy_cleanup(curl);
    return map_curl_error(rc);
}

int BambuFtp::DownloadToMemory(const std::string& remote_path, std::vector<char>& out, const ProgressFn& progress)
{
    out.clear();
    if (!IsConfigured()) { m_last_error = "FTP not configured"; return ERR_CONNECT; }

    CURL* curl = curl_easy_init();
    if (!curl) { m_last_error = "curl init failed"; return ERR_CONNECT; }

    std::string url = "ftps://" + m_host + ":" + std::to_string(m_port) + escape_path(curl, normalize_path(remote_path));

    apply_common_opts(curl, "bblp", m_access_code);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_vector);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);

    ProgressCtx pctx{ &progress };
    if (progress) {
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferinfo_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &pctx);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    }

    CURLcode rc = curl_easy_perform(curl);
    if (rc != CURLE_OK) m_last_error = curl_easy_strerror(rc);
    curl_easy_cleanup(curl);
    return map_curl_error(rc);
}

int BambuFtp::Upload(std::istream& is, std::uint64_t size, const std::string& remote_path, const ProgressFn& progress)
{
    if (!IsConfigured()) { m_last_error = "FTP not configured"; return ERR_CONNECT; }

    CURL* curl = curl_easy_init();
    if (!curl) { m_last_error = "curl init failed"; return ERR_CONNECT; }

    std::string url = "ftps://" + m_host + ":" + std::to_string(m_port) + escape_path(curl, normalize_path(remote_path));

    apply_common_opts(curl, "bblp", m_access_code);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, read_from_istream);
    curl_easy_setopt(curl, CURLOPT_READDATA, &is);
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t) size);
    curl_easy_setopt(curl, CURLOPT_FTP_CREATE_MISSING_DIRS, (long) CURLFTP_CREATE_DIR);

    ProgressCtx pctx{ &progress };
    if (progress) {
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferinfo_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &pctx);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    }

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

    CURLcode rc = curl_easy_perform(curl);
    m_last_error = errbuf[0] ? errbuf : (rc == CURLE_OK ? "" : curl_easy_strerror(rc));
    curl_easy_cleanup(curl);
    return map_curl_error(rc);
}

int BambuFtp::Delete(const std::string& remote_path)
{
    if (!IsConfigured()) { m_last_error = "FTP not configured"; return ERR_CONNECT; }

    CURL* curl = curl_easy_init();
    if (!curl) { m_last_error = "curl init failed"; return ERR_CONNECT; }

    std::string p = normalize_path(remote_path);
    // Split into directory (URL) and filename (DELE argument).
    std::string dir  = "/";
    std::string file = p;
    auto pos = p.find_last_of('/');
    if (pos != std::string::npos) {
        dir  = p.substr(0, pos + 1);
        file = p.substr(pos + 1);
    }
    std::string url = "ftps://" + m_host + ":" + std::to_string(m_port) + escape_path(curl, dir);

    apply_common_opts(curl, "bblp", m_access_code);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);

    std::string cmd = "DELE " + file; // raw filename on the control channel
    struct curl_slist* quote = curl_slist_append(nullptr, cmd.c_str());
    curl_easy_setopt(curl, CURLOPT_QUOTE, quote);

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

    CURLcode rc = curl_easy_perform(curl);
    m_last_error = errbuf[0] ? errbuf : (rc == CURLE_OK ? "" : curl_easy_strerror(rc));

    curl_slist_free_all(quote);
    curl_easy_cleanup(curl);
    return map_curl_error(rc);
}

}} // namespace Slic3r::GUI
