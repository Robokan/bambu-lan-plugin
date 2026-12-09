// libBambuSource stand-in: Bambu Studio's camera and printer-file library.
//
// The camera: printers that stream RTSP (the X1 and H2 series, ...) are played:
// Studio gives "bambu:///rtsps___bblp:<code>@<ip>/streaming/live/1?proto=rtsps";
// this logs in (RTSP digest), asks for the stream over the same TLS connection
// (RTP interleaved), and hands Studio's GStreamer source one H.264 frame per
// sample (Annex B).  The P1/A1 JPEG camera ("bambu:///local/...:6000") and the
// printer's file browser are not provided: those calls fail.
//
// Interface: BambuTunnel.h from Bambu Studio (AGPL-3.0).

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdarg>
#include <cstring>
#include <ctime>
#include <fstream>
#include <mutex>
#include <regex>
#include <string>
#include <vector>

#include "BambuTunnel.h"

using Clock = std::chrono::steady_clock;

// ── log (next to the network plugin's) ──────────────────────────────────────

static void logf(const char* fmt, ...)
{
    static std::mutex mu;
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    const char* cfg = getenv("XDG_CONFIG_HOME");
    std::string path = cfg ? std::string(cfg) + "/BambuStudio/bambu_lan_plugin.log" : "/tmp/bambu_lan_plugin.log";
    std::lock_guard<std::mutex> lk(mu);
    std::ofstream f(path, std::ios::app);
    time_t t = time(nullptr);
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&t));
    f << ts << "  camera: " << msg << "\n";
}

static thread_local std::string g_last_error = "not connected";

static std::string md5hex(const std::string& s)
{
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned n = 0;
    EVP_Digest(s.data(), s.size(), md, &n, EVP_md5(), nullptr);
    std::string o;
    char b[3];
    for (unsigned i = 0; i < n; ++i) { snprintf(b, sizeof b, "%02x", md[i]); o += b; }
    return o;
}

static std::string b64decode(const std::string& in)
{
    std::string out(in.size() * 3 / 4 + 4, '\0');
    int n = EVP_DecodeBlock((unsigned char*) &out[0], (const unsigned char*) in.data(), (int) in.size());
    if (n < 0) return "";
    size_t pad = 0;
    for (size_t i = in.size(); i > 0 && in[i - 1] == '='; --i) ++pad;
    out.resize((size_t) n - pad);
    return out;
}

// ── the tunnel ──────────────────────────────────────────────────────────────

struct Tunnel {
    std::string host, user, pass, path;
    int port = 322;
    bool tls = true;
    int fd = -1;
    SSL_CTX* ctx = nullptr;
    SSL* ssl = nullptr;
    std::string in;                       // bytes read, not yet parsed
    int cseq = 0;
    std::string session, realm, nonce, base_url;
    std::string sps_pps;                  // Annex B, from the SDP
    bool sent_first = false;
    std::string frame, sample;            // the frame being gathered; the one handed out
    bool frame_has_idr = false;
    uint32_t frame_ts = 0;
    bool have_ts = false;
    uint32_t last_ts = 0;
    uint64_t ts_hi = 0;                   // 32-bit RTP time stamps unwrapped
    std::string fu;                       // a fragmented NAL being joined
    Clock::time_point last_keepalive = Clock::now();
    int keepalive_s = 5;
};

static void tunnel_close(Tunnel* t)
{
    if (t->ssl) { SSL_free(t->ssl); t->ssl = nullptr; }
    if (t->fd >= 0) { close(t->fd); t->fd = -1; }
    if (t->ctx) { SSL_CTX_free(t->ctx); t->ctx = nullptr; }
}

static bool wait_fd(int fd, bool write, int ms)
{
    pollfd p{fd, (short) (write ? POLLOUT : POLLIN), 0};
    return poll(&p, 1, ms) > 0;
}

static bool send_all(Tunnel* t, const std::string& d)
{
    size_t off = 0;
    auto end = Clock::now() + std::chrono::seconds(10);
    while (off < d.size()) {
        int n;
        if (t->ssl) {
            n = SSL_write(t->ssl, d.data() + off, (int) (d.size() - off));
            if (n <= 0) {
                int e = SSL_get_error(t->ssl, n);
                if ((e == SSL_ERROR_WANT_WRITE || e == SSL_ERROR_WANT_READ) && Clock::now() < end) {
                    wait_fd(t->fd, e == SSL_ERROR_WANT_WRITE, 100);
                    continue;
                }
                return false;
            }
        } else {
            n = (int) ::send(t->fd, d.data() + off, d.size() - off, MSG_NOSIGNAL);
            if (n < 0) {
                if ((errno == EAGAIN || errno == EWOULDBLOCK) && Clock::now() < end) { wait_fd(t->fd, true, 100); continue; }
                return false;
            }
        }
        off += (size_t) n;
    }
    return true;
}

// Reads what is there (no waiting).  false: the connection is closed.
static bool read_some(Tunnel* t)
{
    char buf[65536];
    for (;;) {
        int n;
        if (t->ssl) {
            n = SSL_read(t->ssl, buf, sizeof buf);
            if (n <= 0) {
                int e = SSL_get_error(t->ssl, n);
                return e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE;
            }
        } else {
            n = (int) ::recv(t->fd, buf, sizeof buf, 0);
            if (n == 0) return false;
            if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK;
        }
        t->in.append(buf, (size_t) n);
        if (t->in.size() > (8u << 20)) return true;
    }
}

static bool tcp_tls_connect(Tunnel* t)
{
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(t->host.c_str(), std::to_string(t->port).c_str(), &hints, &res) != 0 || !res) {
        g_last_error = "cannot resolve " + t->host;
        return false;
    }
    t->fd = socket(AF_INET, SOCK_STREAM, 0);
    fcntl(t->fd, F_SETFL, fcntl(t->fd, F_GETFL) | O_NONBLOCK);
    int r = connect(t->fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (r < 0 && errno != EINPROGRESS) { g_last_error = "cannot connect"; return false; }
    if (r < 0) {
        int err = 0;
        socklen_t len = sizeof err;
        if (!wait_fd(t->fd, true, 6000)) { g_last_error = "camera does not answer"; return false; }
        getsockopt(t->fd, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err) { g_last_error = "cannot connect to the camera"; return false; }
    }
    if (!t->tls) return true;
    t->ctx = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_verify(t->ctx, SSL_VERIFY_NONE, nullptr);   // the printer's own certificate
    SSL_CTX_set_cipher_list(t->ctx, "DEFAULT:@SECLEVEL=1");
    SSL_CTX_set_mode(t->ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    t->ssl = SSL_new(t->ctx);
    SSL_set_fd(t->ssl, t->fd);
    auto end = Clock::now() + std::chrono::seconds(10);
    for (;;) {
        int k = SSL_connect(t->ssl);
        if (k == 1) return true;
        int e = SSL_get_error(t->ssl, k);
        if ((e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) && Clock::now() < end) {
            wait_fd(t->fd, e == SSL_ERROR_WANT_WRITE, 100);
            continue;
        }
        g_last_error = "TLS handshake with the camera failed";
        return false;
    }
}

// Drops an RTSP message at the front of t->in (an answer arriving between
// video packets).  false: not complete yet.
static bool skip_rtsp_message(Tunnel* t, std::string* head_out = nullptr, std::string* body_out = nullptr)
{
    size_t e = t->in.find("\r\n\r\n");
    if (e == std::string::npos) return false;
    std::string head = t->in.substr(0, e);
    size_t len = 0;
    std::smatch m;
    if (std::regex_search(head, m, std::regex("Content-Length:\\s*(\\d+)", std::regex::icase))) len = std::stoul(m[1]);
    if (t->in.size() < e + 4 + len) return false;
    if (head_out) *head_out = head;
    if (body_out) *body_out = t->in.substr(e + 4, len);
    t->in.erase(0, e + 4 + len);
    return true;
}

static std::string auth_header(Tunnel* t, const std::string& method, const std::string& uri)
{
    if (t->nonce.empty()) return "";
    std::string ha1 = md5hex(t->user + ":" + t->realm + ":" + t->pass);
    std::string ha2 = md5hex(method + ":" + uri);
    return "Authorization: Digest username=\"" + t->user + "\", realm=\"" + t->realm + "\", nonce=\"" + t->nonce +
           "\", uri=\"" + uri + "\", response=\"" + md5hex(ha1 + ":" + t->nonce + ":" + ha2) + "\"\r\n";
}

// One request and its answer (logging in again on a 401).  Returns the status code.
static int rtsp_request(Tunnel* t, const std::string& method, const std::string& uri, const std::string& extra,
                        std::string& head, std::string& body)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string req = method + " " + uri + " RTSP/1.0\r\nCSeq: " + std::to_string(++t->cseq) +
                          "\r\nUser-Agent: BambuStudio-LAN\r\n" + extra + auth_header(t, method, uri);
        if (!t->session.empty()) req += "Session: " + t->session + "\r\n";
        if (!send_all(t, req + "\r\n")) { g_last_error = "lost the camera connection"; return -1; }
        auto end = Clock::now() + std::chrono::seconds(10);
        for (;;) {
            // video may already be arriving: skip it while waiting for the answer
            while (!t->in.empty() && t->in[0] == '$') {
                if (t->in.size() < 4) break;
                size_t n = ((uint8_t) t->in[2] << 8) | (uint8_t) t->in[3];
                if (t->in.size() < 4 + n) break;
                t->in.erase(0, 4 + n);
            }
            if (!t->in.empty() && t->in[0] != '$' && skip_rtsp_message(t, &head, &body)) break;
            if (!read_some(t)) { g_last_error = "the camera closed the connection"; return -1; }
            if (Clock::now() > end) { g_last_error = "the camera did not answer " + method; return -1; }
            wait_fd(t->fd, false, 100);
        }
        int code = 0;
        std::smatch m;
        if (std::regex_search(head, m, std::regex("^RTSP/1\\.\\d (\\d+)"))) code = std::stoi(m[1]);
        if (code == 401 && attempt == 0 &&
            std::regex_search(head, m, std::regex("realm=\"([^\"]*)\"[^\\r\\n]*nonce=\"([^\"]*)\""))) {
            t->realm = m[1];
            t->nonce = m[2];
            continue;
        }
        return code;
    }
    return 401;
}

static bool rtsp_start(Tunnel* t)
{
    std::string url = std::string(t->tls ? "rtsps" : "rtsp") + "://" + t->host + ":" + std::to_string(t->port) + t->path;
    std::string head, body;
    int code = rtsp_request(t, "DESCRIBE", url, "Accept: application/sdp\r\n", head, body);
    if (code == 401) { g_last_error = "the camera refused the access code"; return false; }
    if (code != 200) { if (code > 0) g_last_error = "DESCRIBE: " + std::to_string(code); return false; }
    std::smatch m;
    t->base_url = std::regex_search(head, m, std::regex("Content-Base:\\s*(\\S+)", std::regex::icase)) ? std::string(m[1]) : url + "/";
    std::string track = "track1";
    size_t video = body.find("m=video");
    std::string vsec = video == std::string::npos ? body : body.substr(video);
    if (std::regex_search(vsec, m, std::regex("a=control:\\s*(\\S+)"))) track = m[1];
    std::string turl = track.rfind("rtsp", 0) == 0 ? track : (t->base_url.back() == '/' ? t->base_url : t->base_url + "/") + track;
    if (std::regex_search(vsec, m, std::regex("sprop-parameter-sets=([A-Za-z0-9+/=]+),([A-Za-z0-9+/=]+)"))) {
        std::string sps = b64decode(m[1]), pps = b64decode(m[2]);
        if (!sps.empty() && !pps.empty()) t->sps_pps = std::string("\0\0\0\1", 4) + sps + std::string("\0\0\0\1", 4) + pps;
    }
    code = rtsp_request(t, "SETUP", turl, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n", head, body);
    if (code != 200) { if (code > 0) g_last_error = "SETUP: " + std::to_string(code); return false; }
    if (std::regex_search(head, m, std::regex("Session:\\s*([^;\\r\\n]+)(?:;\\s*timeout=(\\d+))?", std::regex::icase))) {
        t->session = m[1];
        if (m[2].matched) t->keepalive_s = std::max(2, std::stoi(m[2]) / 2);
    }
    code = rtsp_request(t, "PLAY", t->base_url, "Range: npt=0.000-\r\n", head, body);
    if (code != 200) { if (code > 0) g_last_error = "PLAY: " + std::to_string(code); return false; }
    t->last_keepalive = Clock::now();
    logf("%s: playing", t->host.c_str());
    return true;
}

// ── H.264 out of RTP ────────────────────────────────────────────────────────

static void add_nal(Tunnel* t, const std::string& nal)
{
    if (nal.empty()) return;
    int type = nal[0] & 0x1F;
    if (type == 5) t->frame_has_idr = true;
    t->frame += std::string("\0\0\0\1", 4) + nal;
}

// A whole frame is ready (the RTP marker bit): true.
static bool take_rtp(Tunnel* t, const std::string& pkt)
{
    if (pkt.size() < 12) return false;
    uint8_t b0 = (uint8_t) pkt[0], b1 = (uint8_t) pkt[1];
    size_t off = 12 + 4 * (b0 & 0x0F);
    if (b0 & 0x10) {
        if (pkt.size() < off + 4) return false;
        off += 4 + 4 * (((uint8_t) pkt[off + 2] << 8) | (uint8_t) pkt[off + 3]);
    }
    if (pkt.size() <= off) return false;
    size_t end = pkt.size();
    if (b0 & 0x20) end -= (uint8_t) pkt[pkt.size() - 1];
    if (end <= off) return false;
    std::string pl = pkt.substr(off, end - off);
    uint32_t ts = ((uint32_t) (uint8_t) pkt[4] << 24) | ((uint32_t) (uint8_t) pkt[5] << 16) | ((uint32_t) (uint8_t) pkt[6] << 8) |
                  (uint8_t) pkt[7];
    if (t->frame.empty()) t->frame_ts = ts;
    int type = pl[0] & 0x1F;
    if (type >= 1 && type <= 23) {
        add_nal(t, pl);
    } else if (type == 24) {                      // STAP-A
        size_t i = 1;
        while (i + 2 <= pl.size()) {
            size_t n = ((uint8_t) pl[i] << 8) | (uint8_t) pl[i + 1];
            if (i + 2 + n > pl.size()) break;
            add_nal(t, pl.substr(i + 2, n));
            i += 2 + n;
        }
    } else if (type == 28 && pl.size() >= 2) {     // FU-A
        uint8_t ind = (uint8_t) pl[0], hdr = (uint8_t) pl[1];
        if (hdr & 0x80) t->fu = std::string(1, (char) ((ind & 0xE0) | (hdr & 0x1F)));
        if (!t->fu.empty()) t->fu += pl.substr(2);
        if ((hdr & 0x40) && !t->fu.empty()) { add_nal(t, t->fu); t->fu.clear(); }
    }
    return (b1 & 0x80) != 0;
}

// ── exports ─────────────────────────────────────────────────────────────────

#define EXPORT extern "C" __attribute__((visibility("default")))

// "bambu:///rtsps___bblp:<code>@<ip>[:port]/streaming/live/1?proto=rtsps&..."
EXPORT int Bambu_Create(Bambu_Tunnel* tunnel, char const* path)
{
    if (tunnel) *tunnel = nullptr;
    std::string url = path ? path : "";
    std::smatch m;
    if (!std::regex_search(url, m, std::regex("bambu:///(rtsps?)___([^:@]*):([^@]*)@([^/:?]+)(?::(\\d+))?(/[^?]*)?"))) {
        g_last_error = "only the RTSP camera is available with the LAN-only plugin";
        logf("not supported: %s", url.substr(0, url.find("passwd") == std::string::npos ? url.find("@") : url.find("passwd")).c_str());
        return -1;
    }
    auto* t = new Tunnel;
    t->tls = m[1] == "rtsps";
    t->user = m[2];
    t->pass = m[3];
    t->host = m[4];
    t->port = m[5].matched ? std::stoi(m[5]) : (t->tls ? 322 : 554);
    t->path = m[6].matched ? std::string(m[6]) : "/streaming/live/1";
    *tunnel = t;
    return 0;
}

EXPORT void Bambu_SetLogger(Bambu_Tunnel, Logger, void*) {}
EXPORT void Bambu_SetStreamInfoCallback(Bambu_Tunnel, StreamInfoCallback, void*) {}
EXPORT void Bambu_SetTrackReporter(Bambu_Tunnel, TrackReporter, void*) {}

EXPORT int Bambu_Open(Bambu_Tunnel tunnel)
{
    auto* t = (Tunnel*) tunnel;
    if (!t) return -1;
    logf("%s:%d: opening", t->host.c_str(), t->port);
    if (!tcp_tls_connect(t) || !rtsp_start(t)) {
        logf("%s: %s", t->host.c_str(), g_last_error.c_str());
        tunnel_close(t);
        return -1;
    }
    return 0;
}

EXPORT int Bambu_StartStream(Bambu_Tunnel tunnel, bool) { return tunnel ? 0 : -1; }
EXPORT int Bambu_StartStreamEx(Bambu_Tunnel tunnel, int) { return tunnel ? 0 : -1; }
EXPORT int Bambu_GetStreamCount(Bambu_Tunnel tunnel) { return tunnel ? 1 : 0; }

EXPORT int Bambu_GetStreamInfo(Bambu_Tunnel tunnel, int index, Bambu_StreamInfo* info)
{
    auto* t = (Tunnel*) tunnel;
    if (!t || !info || index != 0) return -1;
    memset(info, 0, sizeof *info);
    info->type = VIDE;
    info->sub_type = AVC1;
    info->format.video.width = 1920;
    info->format.video.height = 1080;
    info->format.video.frame_rate = 30;
    info->format_type = video_avc_byte_stream;
    info->format_size = (int) t->sps_pps.size();
    info->format_buffer = (const unsigned char*) t->sps_pps.data();
    info->max_frame_size = 4 << 20;
    return 0;
}

EXPORT unsigned long Bambu_GetDuration(Bambu_Tunnel) { return 0; }
EXPORT int Bambu_Seek(Bambu_Tunnel, unsigned long) { return -1; }

EXPORT int Bambu_ReadSample(Bambu_Tunnel tunnel, Bambu_Sample* sample)
{
    auto* t = (Tunnel*) tunnel;
    if (!t || !sample || t->fd < 0) return -1;
    if (Clock::now() - t->last_keepalive > std::chrono::seconds(t->keepalive_s)) {
        std::string req = "GET_PARAMETER " + t->base_url + " RTSP/1.0\r\nCSeq: " + std::to_string(++t->cseq) +
                          "\r\nSession: " + t->session + "\r\n" + auth_header(t, "GET_PARAMETER", t->base_url) + "\r\n";
        if (!send_all(t, req)) { logf("%s: lost (keep-alive)", t->host.c_str()); return -1; }
        t->last_keepalive = Clock::now();
    }
    if (!read_some(t)) {
        logf("%s: the camera closed the stream", t->host.c_str());
        g_last_error = "the camera closed the stream";
        return -1;
    }
    for (;;) {
        if (t->in.empty()) return Bambu_would_block;
        if (t->in[0] != '$') {
            if (!skip_rtsp_message(t)) {
                if (t->in.size() > 65536) t->in.clear();    // lost step: start again at the next packet
                return Bambu_would_block;
            }
            continue;
        }
        if (t->in.size() < 4) return Bambu_would_block;
        int ch = (uint8_t) t->in[1];
        size_t n = ((uint8_t) t->in[2] << 8) | (uint8_t) t->in[3];
        if (t->in.size() < 4 + n) return Bambu_would_block;
        std::string pkt = t->in.substr(4, n);
        t->in.erase(0, 4 + n);
        if (ch != 0) continue;                                   // RTCP
        if (!take_rtp(t, pkt)) continue;
        // a whole frame: wait for the first key frame, with its parameter sets in front
        std::string f;
        f.swap(t->frame);
        bool idr = t->frame_has_idr;
        t->frame_has_idr = false;
        if (!t->sent_first) {
            if (!idr) continue;
            t->sent_first = true;
            if (f.find(std::string("\0\0\0\1\x67", 5)) == std::string::npos &&
                f.find(std::string("\0\0\0\1\x27", 5)) == std::string::npos)
                f = t->sps_pps + f;
        }
        if (t->have_ts && t->frame_ts < t->last_ts && t->last_ts - t->frame_ts > 0x80000000u) t->ts_hi += 1ull << 32;
        t->have_ts = true;
        t->last_ts = t->frame_ts;
        uint64_t ticks = t->ts_hi + t->frame_ts;                 // 90 kHz
        t->sample.swap(f);
        sample->itrack = 0;
        sample->size = (int) t->sample.size();
        sample->flags = idr ? f_sync : 0;
        sample->buffer = (const unsigned char*) t->sample.data();
        sample->decode_time = ticks * 10000000ull / 90000ull;    // 100 ns units
        return Bambu_success;
    }
}

EXPORT int Bambu_SendMessage(Bambu_Tunnel, int, char const*, int) { return -1; }
EXPORT int Bambu_RecvMessage(Bambu_Tunnel, int*, char*, int* len) { if (len) *len = 0; return -1; }

EXPORT void Bambu_Close(Bambu_Tunnel tunnel)
{
    auto* t = (Tunnel*) tunnel;
    if (!t) return;
    if (t->fd >= 0 && !t->session.empty()) {
        std::string req = "TEARDOWN " + t->base_url + " RTSP/1.0\r\nCSeq: " + std::to_string(++t->cseq) + "\r\nSession: " +
                          t->session + "\r\n" + auth_header(t, "TEARDOWN", t->base_url) + "\r\n";
        send_all(t, req);
        logf("%s: closed", t->host.c_str());
    }
    tunnel_close(t);
}

EXPORT void Bambu_Destroy(Bambu_Tunnel tunnel)
{
    auto* t = (Tunnel*) tunnel;
    if (!t) return;
    tunnel_close(t);
    delete t;
}

EXPORT int Bambu_Init() { return 0; }
EXPORT void Bambu_GetSessionStat(Bambu_Tunnel, Bambu_SessionStat* s) { if (s) memset(s, 0, sizeof *s); }
EXPORT void Bambu_Deinit() {}
EXPORT char const* Bambu_GetLastErrorMsg() { return g_last_error.c_str(); }
EXPORT void Bambu_FreeLogMsg(tchar const* msg) { free((void*) msg); }
