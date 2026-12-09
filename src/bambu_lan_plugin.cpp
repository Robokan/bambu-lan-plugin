// bambu_lan_plugin: a LAN-only stand-in for Bambu Studio's closed network plugin
// (libbambu_networking.so), for machines Bambu ships no plugin for (Linux on ARM).
//
// It does what Studio needs for printers in LAN mode:
//   - discovery: SSDP M-SEARCH to port 1990 and NOTIFY broadcasts on 2021;
//   - the printer connection: MQTT 3.1.1 over TLS on 8883 (user bblp, the access code);
//   - printing: the sliced 3MF to the printer's storage by FTPS (implicit TLS, 990),
//     then a project_file command over MQTT.
// No cloud: login, the model mall, cloud printing and the camera are not provided.
//
// Interface: bambu_networking.hpp from Bambu Studio (AGPL-3.0), the version this is built for.
// Log: <Studio's log folder>/bambu_lan_plugin.log

#include <arpa/inet.h>
#include <curl/curl.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

#include "bambu_networking.hpp"

std::string g_log_folder;
std::string g_log_start_time;

using namespace BBL;
using Clock = std::chrono::steady_clock;

#define EXPORT extern "C" __attribute__((visibility("default")))

static const char* kFallbackVersion = "02.09.02.50";

// ── log ─────────────────────────────────────────────────────────────────────

static std::mutex g_log_mu;
static std::string g_log_path;

static void logf(const char* fmt, ...)
{
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (g_log_path.empty()) return;
    std::ofstream f(g_log_path, std::ios::app);
    if (!f) return;
    time_t t = time(nullptr);
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&t));
    f << ts << "  " << msg << "\n";
}

// ── small helpers ───────────────────────────────────────────────────────────

static std::string json_str(const std::string& s)
{
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
            else o += (char) c;
        }
    }
    return o + "\"";
}

static std::string trim(std::string s)
{
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// A JSON array or object given as text, if it looks like one; otherwise "[]".
static std::string raw_json_or(const std::string& s, const char* dflt)
{
    std::string t = trim(s);
    if (!t.empty() && (t[0] == '[' || t[0] == '{')) return t;
    return dflt;
}

static std::string file_md5(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) return "";
    EVP_MD_CTX* c = EVP_MD_CTX_new();
    EVP_DigestInit_ex(c, EVP_md5(), nullptr);
    char buf[1 << 16];
    while (f) {
        f.read(buf, sizeof buf);
        if (f.gcount() > 0) EVP_DigestUpdate(c, buf, (size_t) f.gcount());
    }
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned n = 0;
    EVP_DigestFinal_ex(c, md, &n);
    EVP_MD_CTX_free(c);
    std::string hex;
    char b[3];
    for (unsigned i = 0; i < n; ++i) { snprintf(b, sizeof b, "%02X", md[i]); hex += b; }
    return hex;
}

// A file name the printer takes: no path, no characters FTP or the printer's
// screen dislikes; ends in .gcode.3mf.
static std::string remote_name(std::string base)
{
    size_t slash = base.find_last_of("/\\");
    if (slash != std::string::npos) base = base.substr(slash + 1);
    for (const char* ext : {".gcode.3mf", ".3mf", ".gcode"}) {
        size_t n = strlen(ext);
        if (base.size() > n && base.compare(base.size() - n, n, ext) == 0) { base.resize(base.size() - n); break; }
    }
    std::string o;
    for (unsigned char c : base) {
        if (c <= 0x20 || strchr("/\\:*?\"<>|#%&", c)) o += '_';
        else o += (char) c;
    }
    o = trim(o);
    if (o.empty()) o = "print";
    if (o.size() > 120) o.resize(120);
    return o + ".gcode.3mf";
}

static std::string read_text(const std::string& path)
{
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Studio checks the plugin's version against its own (the first 8 characters,
// "02.09.02").  Read Studio's version from its metainfo so an update of Studio
// does not make it ask for Bambu's plugin again.
static std::string studio_version()
{
    for (const char* p : {"/app/share/metainfo/com.bambulab.BambuStudio.metainfo.xml",
                          "/app/share/appdata/com.bambulab.BambuStudio.appdata.xml"}) {
        std::string x = read_text(p);
        std::smatch m;
        if (std::regex_search(x, m, std::regex("<release[^>]*version=\"(\\d+)\\.(\\d+)\\.(\\d+)(?:\\.(\\d+))?"))) {
            char b[32];
            snprintf(b, sizeof b, "%02d.%02d.%02d.%02d", std::stoi(m[1]), std::stoi(m[2]), std::stoi(m[3]),
                     m[4].matched ? std::stoi(m[4]) : 0);
            return b;
        }
    }
    return kFallbackVersion;
}

// ── TCP + TLS ───────────────────────────────────────────────────────────────

static int tcp_connect(const std::string& ip, int port, int timeout_ms)
{
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t) port);
    if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        if (getaddrinfo(ip.c_str(), nullptr, &hints, &res) != 0 || !res) return -1;
        a.sin_addr = ((sockaddr_in*) res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int r = connect(fd, (sockaddr*) &a, sizeof a);
    if (r < 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (r < 0) {
        pollfd p{fd, POLLOUT, 0};
        if (poll(&p, 1, timeout_ms) <= 0) { close(fd); return -1; }
        int err = 0;
        socklen_t len = sizeof err;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err) { close(fd); return -1; }
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, 1 /*TCP_NODELAY*/, &one, sizeof one);
    return fd;
}

static SSL_CTX* tls_ctx()
{
    static SSL_CTX* ctx = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        ctx = SSL_CTX_new(TLS_client_method());
        // The printer's certificate is its own, signed by Bambu: not checked, as
        // Bambu Studio and the community tools do in LAN mode.
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
        SSL_CTX_set_cipher_list(ctx, "DEFAULT:@SECLEVEL=1");
        SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    });
    return ctx;
}

// ── MQTT 3.1.1 over TLS ─────────────────────────────────────────────────────

static std::string mqtt_varint(size_t n)
{
    std::string o;
    do {
        uint8_t b = n % 128;
        n /= 128;
        if (n) b |= 0x80;
        o += (char) b;
    } while (n);
    return o;
}

static std::string mqtt_str(const std::string& s)
{
    std::string o;
    o += (char) ((s.size() >> 8) & 0xFF);
    o += (char) (s.size() & 0xFF);
    return o + s;
}

struct Mqtt {
    std::string dev_id, ip, user, pass;
    int fd = -1;
    SSL* ssl = nullptr;
    std::mutex io;
    std::string inbuf;
    std::atomic<bool> stop{false};
    std::atomic<bool> alive{false};
    int connack = -1;               // CONNACK return code; -1: none
    Clock::time_point last_send = Clock::now();

    ~Mqtt() { shut(); }

    void shut()
    {
        std::lock_guard<std::mutex> lk(io);
        alive = false;
        if (ssl) { SSL_free(ssl); ssl = nullptr; }
        if (fd >= 0) { close(fd); fd = -1; }
    }

    bool wait_io(int err, int timeout_ms)
    {
        pollfd p{fd, (short) (err == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN), 0};
        return poll(&p, 1, timeout_ms) > 0;
    }

    bool write_all(const std::string& data)
    {
        std::lock_guard<std::mutex> lk(io);
        if (!ssl) return false;
        size_t off = 0;
        auto end = Clock::now() + std::chrono::seconds(15);
        while (off < data.size()) {
            int n = SSL_write(ssl, data.data() + off, (int) (data.size() - off));
            if (n > 0) { off += (size_t) n; continue; }
            int e = SSL_get_error(ssl, n);
            if ((e == SSL_ERROR_WANT_WRITE || e == SSL_ERROR_WANT_READ) && Clock::now() < end) {
                wait_io(e, 200);
                continue;
            }
            return false;
        }
        last_send = Clock::now();
        return true;
    }

    // Reads what is there; false once the connection is closed.
    bool read_available()
    {
        std::lock_guard<std::mutex> lk(io);
        if (!ssl) return false;
        char buf[16384];
        for (;;) {
            int n = SSL_read(ssl, buf, sizeof buf);
            if (n > 0) { inbuf.append(buf, (size_t) n); continue; }
            int e = SSL_get_error(ssl, n);
            if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return true;
            return false;
        }
    }

    bool next_packet(uint8_t& type, uint8_t& flags, std::string& body)
    {
        if (inbuf.size() < 2) return false;
        size_t len = 0, mult = 1, i = 1;
        for (;; ++i) {
            if (i >= inbuf.size() || i > 4) return false;
            uint8_t b = (uint8_t) inbuf[i];
            len += (b & 0x7F) * mult;
            mult *= 128;
            if (!(b & 0x80)) break;
        }
        size_t hdr = i + 1;
        if (inbuf.size() < hdr + len) return false;
        type = (uint8_t) inbuf[0] >> 4;
        flags = (uint8_t) inbuf[0] & 0x0F;
        body = inbuf.substr(hdr, len);
        inbuf.erase(0, hdr + len);
        return true;
    }

    // Waits for one packet, up to timeout_ms.
    bool wait_packet(uint8_t& type, uint8_t& flags, std::string& body, int timeout_ms)
    {
        auto end = Clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (next_packet(type, flags, body)) return true;
            // The printer may answer and close at once (a refused login: CONNACK 5,
            // then the end): take what arrived before the close first.
            bool open = read_available();
            if (next_packet(type, flags, body)) return true;
            if (!open) return false;
            int left = (int) std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
            if (left <= 0 || stop) return false;
            pollfd p{fd, POLLIN, 0};
            poll(&p, 1, std::min(left, 200));
        }
    }

    // TCP, TLS, CONNECT, CONNACK.  connack: the printer's answer (5: wrong access code).
    bool open(int timeout_ms = 10000)
    {
        fd = tcp_connect(ip, 8883, 6000);
        if (fd < 0) { logf("mqtt %s: no TCP connection on 8883", ip.c_str()); return false; }
        ssl = SSL_new(tls_ctx());
        SSL_set_fd(ssl, fd);
        auto end = Clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            int r = SSL_connect(ssl);
            if (r == 1) break;
            int e = SSL_get_error(ssl, r);
            if ((e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) && Clock::now() < end) {
                wait_io(e, 200);
                continue;
            }
            unsigned long ec = ERR_get_error();
            logf("mqtt %s: TLS handshake failed (%s)", ip.c_str(), ec ? ERR_error_string(ec, nullptr) : "timeout");
            return false;
        }
        std::string client = "bbl-lan-" + std::to_string(getpid()) + "-" + std::to_string(rand() % 100000);
        std::string var = mqtt_str("MQTT") + std::string("\x04\xC2", 2) + std::string("\x00\x3C", 2); // 3.1.1, user+pass+clean, 60 s
        std::string body = var + mqtt_str(client) + mqtt_str(user) + mqtt_str(pass);
        if (!write_all(std::string(1, '\x10') + mqtt_varint(body.size()) + body)) return false;
        uint8_t t = 0, f = 0;
        std::string b;
        if (!wait_packet(t, f, b, timeout_ms) || t != 2 || b.size() < 2) {
            logf("mqtt %s: no CONNACK", ip.c_str());
            return false;
        }
        connack = (uint8_t) b[1];
        if (connack != 0) { logf("mqtt %s: login refused, code %d", ip.c_str(), connack); return false; }
        alive = true;
        return true;
    }

    bool subscribe(const std::string& topic)
    {
        std::string body = std::string("\x00\x01", 2) + mqtt_str(topic) + std::string(1, '\0');
        return write_all(std::string(1, '\x82') + mqtt_varint(body.size()) + body);
    }

    bool publish(const std::string& topic, const std::string& payload)
    {
        std::string body = mqtt_str(topic) + payload;
        return write_all(std::string(1, '\x30') + mqtt_varint(body.size()) + body);
    }

    bool ping() { return write_all(std::string("\xC0\x00", 2)); }

    void disconnect()
    {
        write_all(std::string("\xE0\x00", 2));
        shut();
    }
};

static bool parse_publish(uint8_t flags, const std::string& body, std::string& topic, std::string& payload)
{
    if (body.size() < 2) return false;
    size_t n = ((uint8_t) body[0] << 8) | (uint8_t) body[1];
    if (body.size() < 2 + n) return false;
    topic = body.substr(2, n);
    size_t off = 2 + n;
    if ((flags >> 1) & 3) off += 2;
    payload = off <= body.size() ? body.substr(off) : "";
    return true;
}

// ── the agent ───────────────────────────────────────────────────────────────

struct Core {
    std::mutex mu;
    OnMsgArrivedFn on_ssdp;
    OnLocalConnectedFn on_local_connect;
    OnMessageFn on_local_message;
    OnPrinterConnectedFn on_printer_connected;
    std::shared_ptr<Mqtt> conn;
    std::atomic<bool> closing{false};

    // the last project_file answer seen from each printer
    std::mutex ack_mu;
    std::condition_variable ack_cv;
    std::map<std::string, std::string> project_ack;
    int ack_gen = 0;

    // discovery
    std::atomic<bool> discovering{false};
    std::atomic<int> disc_gen{0};
    std::set<std::string> known_ips;
    std::map<std::string, std::string> dev_types;   // dev_id -> model code, from discovery

    void note_message(const std::string& dev_id, const std::string& payload)
    {
        if (payload.find("\"project_file\"") == std::string::npos) return;
        std::lock_guard<std::mutex> lk(ack_mu);
        project_ack[dev_id] = payload;
        ++ack_gen;
        ack_cv.notify_all();
    }
};

struct Agent {
    std::shared_ptr<Core> core = std::make_shared<Core>();
    std::string log_dir, config_dir;
};

static Agent* A(void* p) { return static_cast<Agent*>(p); }

// The connection's reader: hands every report to Studio, pings, says when it is lost.
static void run_connection(std::shared_ptr<Core> core, std::shared_ptr<Mqtt> m)
{
    while (!m->stop && !core->closing) {
        bool open = m->read_available();      // what arrived before a close is still handed on
        uint8_t t, f;
        std::string body;
        while (m->next_packet(t, f, body)) {
            if (t == 3) {
                std::string topic, payload;
                if (!parse_publish(f, body, topic, payload)) continue;
                core->note_message(m->dev_id, payload);
                OnMessageFn fn;
                {
                    std::lock_guard<std::mutex> lk(core->mu);
                    fn = core->on_local_message;
                }
                if (fn && !m->stop && !core->closing) fn(m->dev_id, payload);
            }
        }
        if (!open) break;
        if (Clock::now() - m->last_send > std::chrono::seconds(30) && !m->ping()) break;
        pollfd p{m->fd, POLLIN, 0};
        if (m->fd >= 0) poll(&p, 1, 200);
    }
    bool lost = !m->stop && !core->closing;
    m->shut();
    logf("mqtt %s: connection %s", m->ip.c_str(), lost ? "lost" : "closed");
    if (lost) {
        OnLocalConnectedFn fn;
        {
            std::lock_guard<std::mutex> lk(core->mu);
            if (core->conn == m) core->conn.reset();
            fn = core->on_local_connect;
        }
        if (fn) fn(ConnectStatusLost, m->dev_id, "");
    }
}

// ── discovery ───────────────────────────────────────────────────────────────

static std::set<std::string> config_ips()
{
    std::set<std::string> ips;
    const char* home = getenv("HOME");
    if (!home) return ips;
    std::string ini = read_text(std::string(home) + "/.config/bambu-print/printer.ini");
    std::smatch m;
    if (std::regex_search(ini, m, std::regex("(?:^|\\n)\\s*ip\\s*=\\s*([0-9.]+)"))) ips.insert(m[1]);
    return ips;
}

static std::string ssdp_to_json(const std::string& pkt, const std::string& from_ip)
{
    if (pkt.find("bambulab-com:device:3dprinter") == std::string::npos) return "";
    std::map<std::string, std::string> h;
    std::istringstream ss(pkt);
    std::string line;
    while (std::getline(ss, line)) {
        size_t c = line.find(':');
        if (c == std::string::npos) continue;
        std::string k = trim(line.substr(0, c)), v = trim(line.substr(c + 1));
        for (auto& ch : k) ch = (char) tolower((unsigned char) ch);
        h[k] = v;
    }
    std::string ip = h.count("location") ? h["location"] : from_ip;
    if (ip.empty()) ip = from_ip;
    std::string id = h["usn"];
    if (id.empty()) return "";
    std::ostringstream o;
    o << "{\"dev_name\":" << json_str(h.count("devname.bambu.com") ? h["devname.bambu.com"] : id)
      << ",\"dev_id\":" << json_str(id)
      << ",\"dev_ip\":" << json_str(ip)
      << ",\"dev_type\":" << json_str(h["devmodel.bambu.com"])
      << ",\"dev_signal\":" << json_str(h["devsignal.bambu.com"])
      << ",\"connect_type\":" << json_str(h.count("devconnect.bambu.com") ? h["devconnect.bambu.com"] : "lan")
      << ",\"bind_state\":" << json_str(h.count("devbind.bambu.com") ? h["devbind.bambu.com"] : "free")
      << ",\"sec_link\":" << json_str(h["devseclink.bambu.com"])
      << ",\"ssdp_version\":" << json_str(h["devversion.bambu.com"])
      << ",\"connection_name\":" << json_str("") << "}";
    return o.str();
}

static int udp_socket(int port)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t) port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (sockaddr*) &a, sizeof a) < 0) { close(s); return -1; }
    return s;
}

static void run_discovery(std::shared_ptr<Core> core, int gen)
{
    int notify = udp_socket(2021);          // printers' NOTIFY broadcasts
    int search = udp_socket(0);             // our M-SEARCH and the printers' answers
    if (notify < 0) logf("discovery: port 2021 is taken; answers to searches only");
    const std::string msearch =
        "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1990\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\n"
        "ST: urn:bambulab-com:device:3dprinter:1\r\n\r\n";
    auto last_search = Clock::now() - std::chrono::seconds(60);
    while (core->discovering && core->disc_gen == gen && !core->closing) {
        if (Clock::now() - last_search > std::chrono::seconds(5) && search >= 0) {
            last_search = Clock::now();
            std::set<std::string> targets = {"255.255.255.255", "239.255.255.250"};
            for (auto& ip : config_ips()) targets.insert(ip);
            {
                std::lock_guard<std::mutex> lk(core->mu);
                for (auto& ip : core->known_ips) targets.insert(ip);
            }
            for (auto& ip : targets) {
                sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(1990);
                if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) == 1)
                    sendto(search, msearch.data(), msearch.size(), 0, (sockaddr*) &a, sizeof a);
            }
        }
        pollfd p[2] = {{notify, POLLIN, 0}, {search, POLLIN, 0}};
        if (poll(p, 2, 500) <= 0) continue;
        for (auto& pf : p) {
            if (pf.fd < 0 || !(pf.revents & POLLIN)) continue;
            char buf[4096];
            sockaddr_in from{};
            socklen_t fl = sizeof from;
            ssize_t n = recvfrom(pf.fd, buf, sizeof buf - 1, 0, (sockaddr*) &from, &fl);
            if (n <= 0) continue;
            char ipbuf[64];
            inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof ipbuf);
            std::string js = ssdp_to_json(std::string(buf, (size_t) n), ipbuf);
            if (js.empty()) continue;
            {
                std::smatch mi, mt;
                if (std::regex_search(js, mi, std::regex("\"dev_id\":\"([^\"]*)\"")) &&
                    std::regex_search(js, mt, std::regex("\"dev_type\":\"([^\"]*)\""))) {
                    std::lock_guard<std::mutex> lk(core->mu);
                    core->dev_types[mi[1]] = mt[1];
                }
            }
            OnMsgArrivedFn fn;
            {
                std::lock_guard<std::mutex> lk(core->mu);
                fn = core->on_ssdp;
            }
            if (fn && core->discovering && !core->closing) fn(js);
        }
    }
    if (notify >= 0) close(notify);
    if (search >= 0) close(search);
}

// ── FTPS upload ─────────────────────────────────────────────────────────────

struct UploadCtx {
    std::function<bool(int)> progress;   // false: cancel
    int last = -1;
};

static int xfer_cb(void* p, curl_off_t, curl_off_t, curl_off_t ultotal, curl_off_t ulnow)
{
    auto* u = (UploadCtx*) p;
    if (!u->progress || ultotal <= 0) return 0;
    int pct = (int) (ulnow * 100 / ultotal);
    if (pct == u->last) return 0;
    u->last = pct;
    return u->progress(pct) ? 0 : 1;
}

// 0, or a curl error code (CURLE_ABORTED_BY_CALLBACK when cancelled).
static int ftps_upload(const std::string& ip, const std::string& user, const std::string& pass,
                       const std::string& local, const std::string& remote, std::function<bool(int)> progress,
                       std::string& err)
{
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    FILE* f = fopen(local.c_str(), "rb");
    if (!f) { err = "cannot open " + local; return -1; }
    struct stat st{};
    fstat(fileno(f), &st);
    CURL* c = curl_easy_init();
    std::string path;
    std::istringstream segs(remote);
    std::string seg;
    while (std::getline(segs, seg, '/')) {
        if (seg.empty()) continue;
        char* e = curl_easy_escape(c, seg.c_str(), (int) seg.size());
        path += "/" + std::string(e);
        curl_free(e);
    }
    std::string url = "ftps://" + ip + ":990" + path;
    UploadCtx ctx{progress};
    char ebuf[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_USERNAME, user.c_str());
    curl_easy_setopt(c, CURLOPT_PASSWORD, pass.c_str());
    curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(c, CURLOPT_READDATA, f);
    curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, (curl_off_t) st.st_size);
    curl_easy_setopt(c, CURLOPT_USE_SSL, (long) CURLUSESSL_ALL);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(c, CURLOPT_FTP_USE_EPSV, 0L);
    curl_easy_setopt(c, CURLOPT_FTP_SKIP_PASV_IP, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, ebuf);
    CURLcode r = curl_easy_perform(c);
    curl_easy_cleanup(c);
    fclose(f);
    if (r != CURLE_OK) err = ebuf[0] ? ebuf : curl_easy_strerror(r);
    logf("ftps %s -> %s: %s", local.c_str(), remote.c_str(), r == CURLE_OK ? "ok" : err.c_str());
    return (int) r;
}

// The FTP folder Studio gives (from the printer's profile) and the name in it.
static std::string ftp_path(const PrintParams& p, const std::string& name)
{
    std::string folder = p.ftp_folder;
    while (!folder.empty() && folder.front() == '/') folder.erase(0, 1);
    while (!folder.empty() && folder.back() == '/') folder.pop_back();
    if (folder == "sdcard") folder.clear();          // the FTP root is the storage
    return folder.empty() ? name : folder + "/" + name;
}

// ── printing ────────────────────────────────────────────────────────────────

// The X1, P1 and A1 series take the file as file:///sdcard/<path>; every later
// model (H2D, H2S, P2S, ...) as ftp:///<path>, and refuses the other (0500 4002).
static bool legacy_sdcard_model(const std::string& type)
{
    static const std::set<std::string> legacy = {"BL-P001", "BL-P002", "3DPrinter-X1", "3DPrinter-X1-Carbon", "C11", "C12",
                                                 "C13", "N1", "N2S"};
    return legacy.count(type) > 0;
}

static std::string project_file_cmd(const PrintParams& p, const std::string& path, const std::string& md5, int seq,
                                     const std::string& dev_type)
{
    int plate = p.plate_index > 0 ? p.plate_index : 1;
    std::string task = p.task_name.empty() ? p.project_name : p.task_name;
    if (task.empty()) task = remote_name(path).substr(0, remote_name(path).size() - 10);
    std::ostringstream o;
    o << "{\"print\":{"
      << "\"sequence_id\":" << json_str(std::to_string(seq))
      << ",\"command\":\"project_file\""
      << ",\"param\":" << json_str("Metadata/plate_" + std::to_string(plate) + ".gcode")
      << ",\"url\":" << json_str((legacy_sdcard_model(dev_type) ? "file:///sdcard/" : "ftp:///") + path)
      << ",\"file\":" << json_str("")
      << ",\"md5\":" << json_str(md5)
      << ",\"subtask_name\":" << json_str(task)
      << ",\"project_id\":\"0\",\"profile_id\":\"0\",\"task_id\":\"0\",\"subtask_id\":\"0\""
      << ",\"timelapse\":" << (p.task_record_timelapse ? "true" : "false")
      << ",\"bed_type\":" << json_str(p.task_bed_type.empty() ? "auto" : p.task_bed_type)
      << ",\"bed_levelling\":" << (p.task_bed_leveling ? "true" : "false")
      << ",\"bed_leveling\":" << (p.task_bed_leveling ? "true" : "false")
      << ",\"auto_bed_leveling\":" << p.auto_bed_leveling
      << ",\"flow_cali\":" << (p.task_flow_cali ? "true" : "false")
      << ",\"extrude_cali_flag\":" << p.auto_flow_cali
      << ",\"nozzle_offset_cali\":" << p.auto_offset_cali
      << ",\"extrude_cali_manual_mode\":" << p.extruder_cali_manual_mode
      << ",\"vibration_cali\":" << (p.task_vibration_cali ? "true" : "false")
      << ",\"layer_inspect\":" << (p.task_layer_inspect ? "true" : "false")
      << ",\"use_ams\":" << (p.task_use_ams ? "true" : "false")
      << ",\"ams_mapping\":" << raw_json_or(p.ams_mapping, "[]");
    if (!trim(p.ams_mapping2).empty()) o << ",\"ams_mapping2\":" << raw_json_or(p.ams_mapping2, "[]");
    if (!trim(p.nozzle_mapping).empty()) o << ",\"nozzle_mapping\":" << raw_json_or(p.nozzle_mapping, "[]");
    o << ",\"ext_change_assist\":" << (p.task_ext_change_assist ? "true" : "false")
      << ",\"cfg\":\"0\"}}";
    return o.str();
}

// Sends a command to the printer: through Studio's connection to it when there
// is one, else through a connection of its own.  Waits up to wait_ms for the
// printer's project_file answer; result: "" (no answer), else the answer.
static int send_print_command(Core& core, const PrintParams& p, const std::string& cmd, int wait_ms, std::string& answer)
{
    std::shared_ptr<Mqtt> m;
    {
        std::lock_guard<std::mutex> lk(core.mu);
        if (core.conn && core.conn->alive && core.conn->dev_id == p.dev_id) m = core.conn;
    }
    int gen0;
    {
        std::lock_guard<std::mutex> lk(core.ack_mu);
        gen0 = core.ack_gen;
        core.project_ack.erase(p.dev_id);
    }
    std::string topic = "device/" + p.dev_id + "/request";
    if (m) {
        if (!m->publish(topic, cmd)) return BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED;
        std::unique_lock<std::mutex> lk(core.ack_mu);
        core.ack_cv.wait_for(lk, std::chrono::milliseconds(wait_ms),
                             [&] { return core.ack_gen != gen0 && core.project_ack.count(p.dev_id); });
        if (core.project_ack.count(p.dev_id)) answer = core.project_ack[p.dev_id];
        return 0;
    }
    auto own = std::make_shared<Mqtt>();
    own->dev_id = p.dev_id;
    own->ip = p.dev_ip;
    own->user = p.username.empty() ? "bblp" : p.username;
    own->pass = p.password;
    if (!own->open()) return BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED;
    own->subscribe("device/" + p.dev_id + "/report");
    if (!own->publish(topic, cmd)) return BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED;
    auto end = Clock::now() + std::chrono::milliseconds(wait_ms);
    while (Clock::now() < end) {
        uint8_t t, f;
        std::string body, tp, payload;
        int left = (int) std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
        if (!own->wait_packet(t, f, body, std::max(left, 1))) break;
        if (t == 3 && parse_publish(f, body, tp, payload) && payload.find("\"project_file\"") != std::string::npos) {
            answer = payload;
            break;
        }
    }
    own->disconnect();
    return 0;
}

static bool answer_failed(const std::string& answer, std::string& why)
{
    std::smatch m;
    if (!std::regex_search(answer, m, std::regex("\"result\"\\s*:\\s*\"([^\"]*)\""))) return false;
    std::string r = m[1];
    for (auto& c : r) c = (char) tolower((unsigned char) c);
    if (r == "success" || r.empty()) return false;
    why = answer.size() > 4000 ? answer.substr(0, 4000) : answer;
    return true;
}

static int do_local_print(Agent* a, PrintParams p, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, bool upload)
{
    auto status = [&](int stage, int code, const std::string& info) { if (update_fn) update_fn(stage, code, info); };
    auto cancelled = [&] { return cancel_fn && cancel_fn(); };
    logf("print: dev %s ip %s plate %d file %s folder '%s' upload %d", p.dev_id.c_str(), p.dev_ip.c_str(), p.plate_index,
         p.filename.c_str(), p.ftp_folder.c_str(), (int) upload);
    status(PrintingStageCreate, 0, "");
    std::string path, md5;
    if (upload) {
        struct stat st{};
        if (stat(p.filename.c_str(), &st) != 0) return BAMBU_NETWORK_ERR_FILE_NOT_EXIST;
        if (st.st_size > (off_t) 1024 * 1024 * 1024) return BAMBU_NETWORK_ERR_PRINT_LP_FILE_OVER_SIZE;
        md5 = file_md5(p.filename);
        path = ftp_path(p, remote_name(p.task_name.empty() ? p.filename : p.task_name));
        std::string err;
        int r = ftps_upload(p.dev_ip, p.username.empty() ? "bblp" : p.username, p.password, p.filename, path,
                            [&](int pct) {
                                status(PrintingStageUpload, pct, std::to_string(pct) + "%");
                                return !cancelled();
                            },
                            err);
        if (r == CURLE_ABORTED_BY_CALLBACK || cancelled()) return BAMBU_NETWORK_ERR_CANCELED;
        if (r != 0) {
            status(PrintingStageERROR, BAMBU_NETWORK_ERR_PRINT_LP_UPLOAD_FTP_FAILED, err);
            return BAMBU_NETWORK_ERR_PRINT_LP_UPLOAD_FTP_FAILED;
        }
    } else {
        path = p.dst_file;
        while (!path.empty() && path.front() == '/') path.erase(0, 1);
        if (path.compare(0, 7, "sdcard/") == 0) path.erase(0, 7);
    }
    if (cancelled()) return BAMBU_NETWORK_ERR_CANCELED;
    status(PrintingStageSending, 0, "");
    static std::atomic<int> seq{20000};
    std::string answer, why;
    std::string dev_type;
    {
        std::lock_guard<std::mutex> lk(a->core->mu);
        auto it = a->core->dev_types.find(p.dev_id);
        if (it != a->core->dev_types.end()) dev_type = it->second;
    }
    std::string cmd = project_file_cmd(p, path, md5, ++seq, dev_type);
    logf("print: model %s, command %s", dev_type.c_str(), cmd.c_str());
    int r = send_print_command(*a->core, p, cmd, 10000, answer);
    if (r != 0) {
        status(PrintingStageERROR, r, "could not send the print command");
        return r;
    }
    if (answer_failed(answer, why)) {
        logf("print: the printer refused it: %s", why.c_str());
        std::smatch mr;
        if (std::regex_search(answer, mr, std::regex("\"reason\"\\s*:\\s*\"([^\"]*)\""))) why = mr[1];
        status(PrintingStageERROR, BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED, why);
        return BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED;
    }
    logf("print: sent%s", answer.empty() ? " (no answer yet)" : ", the printer took it");
    status(PrintingStageFinished, 0, "3");
    return 0;
}

// ── exports: the agent ──────────────────────────────────────────────────────

EXPORT bool bambu_network_check_debug_consistent(bool) { return true; }
EXPORT std::string bambu_network_get_version(void) { return studio_version(); }

EXPORT void* bambu_network_create_agent(std::string log_dir)
{
    auto* a = new Agent;
    a->log_dir = log_dir;
    {
        std::lock_guard<std::mutex> lk(g_log_mu);
        g_log_path = (log_dir.empty() ? std::string("/tmp") : log_dir) + "/bambu_lan_plugin.log";
    }
    logf("agent created (LAN-only plugin, reporting version %s)", studio_version().c_str());
    return a;
}

EXPORT int bambu_network_destroy_agent(void* agent)
{
    Agent* a = A(agent);
    if (!a) return 0;
    a->core->closing = true;
    a->core->discovering = false;
    std::shared_ptr<Mqtt> m;
    {
        std::lock_guard<std::mutex> lk(a->core->mu);
        m = a->core->conn;
        a->core->conn.reset();
        a->core->on_ssdp = nullptr;
        a->core->on_local_connect = nullptr;
        a->core->on_local_message = nullptr;
        a->core->on_printer_connected = nullptr;
    }
    if (m) m->stop = true;
    logf("agent destroyed");
    delete a;
    return 0;
}

EXPORT int bambu_network_init_log(void*) { return 0; }
EXPORT int bambu_network_set_config_dir(void* agent, std::string dir) { if (A(agent)) A(agent)->config_dir = dir; return 0; }
EXPORT int bambu_network_set_cert_file(void*, std::string, std::string) { return 0; }
EXPORT int bambu_network_set_country_code(void*, std::string) { return 0; }
EXPORT int bambu_network_start(void*) { return 0; }

EXPORT int bambu_network_set_on_ssdp_msg_fn(void* agent, OnMsgArrivedFn fn)
{
    std::lock_guard<std::mutex> lk(A(agent)->core->mu);
    A(agent)->core->on_ssdp = fn;
    return 0;
}
EXPORT int bambu_network_set_on_local_connect_fn(void* agent, OnLocalConnectedFn fn)
{
    std::lock_guard<std::mutex> lk(A(agent)->core->mu);
    A(agent)->core->on_local_connect = fn;
    return 0;
}
EXPORT int bambu_network_set_on_local_message_fn(void* agent, OnMessageFn fn)
{
    std::lock_guard<std::mutex> lk(A(agent)->core->mu);
    A(agent)->core->on_local_message = fn;
    return 0;
}
EXPORT int bambu_network_set_on_printer_connected_fn(void* agent, OnPrinterConnectedFn fn)
{
    std::lock_guard<std::mutex> lk(A(agent)->core->mu);
    A(agent)->core->on_printer_connected = fn;
    return 0;
}
EXPORT int bambu_network_set_on_user_login_fn(void*, OnUserLoginFn) { return 0; }
EXPORT int bambu_network_set_on_server_connected_fn(void*, OnServerConnectedFn) { return 0; }
EXPORT int bambu_network_set_on_http_error_fn(void*, OnHttpErrorFn) { return 0; }
EXPORT int bambu_network_set_get_country_code_fn(void*, GetCountryCodeFn) { return 0; }
EXPORT int bambu_network_set_on_subscribe_failure_fn(void*, GetSubscribeFailureFn) { return 0; }
EXPORT int bambu_network_set_on_message_fn(void*, OnMessageFn) { return 0; }
EXPORT int bambu_network_set_on_user_message_fn(void*, OnMessageFn) { return 0; }
EXPORT int bambu_network_set_queue_on_main_fn(void*, QueueOnMainFn) { return 0; }
EXPORT int bambu_network_set_server_callback(void*, OnServerErrFn) { return 0; }

// no cloud
EXPORT int bambu_network_connect_server(void*) { return 0; }
EXPORT bool bambu_network_is_server_connected(void*) { return false; }
EXPORT int bambu_network_refresh_connection(void*) { return 0; }
EXPORT int bambu_network_start_subscribe(void*, std::string) { return 0; }
EXPORT int bambu_network_stop_subscribe(void*, std::string) { return 0; }
EXPORT int bambu_network_add_subscribe(void*, std::vector<std::string>) { return 0; }
EXPORT int bambu_network_del_subscribe(void*, std::vector<std::string>) { return 0; }
EXPORT void bambu_network_enable_multi_machine(void*, bool) {}
EXPORT int bambu_network_send_message(void*, std::string, std::string, int, int) { return BAMBU_NETWORK_ERR_SEND_MSG_FAILED; }
EXPORT bool bambu_network_is_user_login(void*) { return false; }
EXPORT int bambu_network_user_logout(void*, bool) { return 0; }
EXPORT std::string bambu_network_get_user_id(void*) { return ""; }
EXPORT std::string bambu_network_get_user_name(void*) { return ""; }
EXPORT std::string bambu_network_get_user_avatar(void*) { return ""; }
EXPORT std::string bambu_network_get_user_nickanme(void*) { return ""; }
EXPORT std::string bambu_network_get_bambulab_host(void*) { return "https://bambulab.com"; }
EXPORT std::string bambu_network_get_user_selected_machine(void*) { return ""; }
EXPORT int bambu_network_set_user_selected_machine(void*, std::string) { return 0; }
EXPORT int bambu_network_set_extra_http_header(void*, std::map<std::string, std::string>) { return 0; }
EXPORT int bambu_network_update_cert(void*) { return 0; }
EXPORT void bambu_network_install_device_cert(void*, std::string, bool) {}
EXPORT int bambu_network_track_enable(void*, bool) { return 0; }
EXPORT int bambu_network_track_remove_files(void*) { return 0; }
EXPORT int bambu_network_track_event(void*, std::string, std::string) { return 0; }
EXPORT int bambu_network_track_header(void*, std::string) { return 0; }
EXPORT int bambu_network_track_update_property(void*, std::string, std::string, std::string) { return 0; }
EXPORT int bambu_network_track_get_property(void*, std::string, std::string& value, std::string) { value.clear(); return 0; }
// Studio calls these three without checking they exist
EXPORT int bambu_network_get_model_mall_home_url(void*, std::string* url) { if (url) url->clear(); return -1; }
EXPORT int bambu_network_get_model_mall_detail_url(void*, std::string* url, std::string) { if (url) url->clear(); return -1; }
EXPORT int bambu_network_put_model_mall_rating(void*, int, int, std::string, std::vector<std::string>, unsigned int& http_code,
                                               std::string& http_error)
{
    http_code = 0;
    http_error = "not available in LAN-only mode";
    return -1;
}

// ── exports: LAN ────────────────────────────────────────────────────────────

EXPORT bool bambu_network_start_discovery(void* agent, bool start, bool /*sending*/)
{
    auto core = A(agent)->core;
    if (!start) {
        core->discovering = false;
        return true;
    }
    if (core->discovering) return true;
    core->discovering = true;
    int gen = ++core->disc_gen;
    std::thread(run_discovery, core, gen).detach();
    logf("discovery started");
    return true;
}

EXPORT int bambu_network_connect_printer(void* agent, std::string dev_id, std::string dev_ip, std::string username,
                                         std::string password, bool use_ssl)
{
    auto core = A(agent)->core;
    std::shared_ptr<Mqtt> old;
    auto m = std::make_shared<Mqtt>();
    m->dev_id = dev_id;
    m->ip = dev_ip;
    m->user = username.empty() ? "bblp" : username;
    m->pass = password;
    {
        std::lock_guard<std::mutex> lk(core->mu);
        old = core->conn;
        core->conn = m;
        core->known_ips.insert(dev_ip);
    }
    if (old) old->stop = true;
    logf("connect: dev %s ip %s (ssl %d)", dev_id.c_str(), dev_ip.c_str(), (int) use_ssl);
    std::thread([core, m] {
        bool ok = m->open();
        OnLocalConnectedFn fn;
        {
            std::lock_guard<std::mutex> lk(core->mu);
            fn = core->on_local_connect;
            if (!ok && core->conn == m) core->conn.reset();
        }
        if (m->stop || core->closing) { m->shut(); return; }
        if (!ok) {
            m->shut();
            std::string code = m->connack > 0 ? std::to_string(m->connack) : "-1";
            if (fn) fn(ConnectStatusFailed, m->dev_id, code);
            return;
        }
        m->subscribe("device/" + m->dev_id + "/report");
        logf("connect: dev %s connected", m->dev_id.c_str());
        if (fn) fn(ConnectStatusOk, m->dev_id, "0");
        run_connection(core, m);
    }).detach();
    return 0;
}

EXPORT int bambu_network_disconnect_printer(void* agent)
{
    auto core = A(agent)->core;
    std::shared_ptr<Mqtt> m;
    {
        std::lock_guard<std::mutex> lk(core->mu);
        m = core->conn;
        core->conn.reset();
    }
    if (m) {
        m->stop = true;
        logf("disconnect: dev %s", m->dev_id.c_str());
    }
    return 0;
}

EXPORT int bambu_network_send_message_to_printer(void* agent, std::string dev_id, std::string json_str, int, int)
{
    auto core = A(agent)->core;
    std::shared_ptr<Mqtt> m;
    {
        std::lock_guard<std::mutex> lk(core->mu);
        m = core->conn;
    }
    if (!m || !m->alive || (!dev_id.empty() && m->dev_id != dev_id)) return BAMBU_NETWORK_ERR_SEND_MSG_FAILED;
    return m->publish("device/" + m->dev_id + "/request", json_str) ? 0 : BAMBU_NETWORK_ERR_SEND_MSG_FAILED;
}

EXPORT int bambu_network_start_local_print(void* agent, PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn)
{
    return do_local_print(A(agent), params, update_fn, cancel_fn, true);
}

EXPORT int bambu_network_start_local_print_with_record(void* agent, PrintParams params, OnUpdateStatusFn update_fn,
                                                       WasCancelledFn cancel_fn, OnWaitFn)
{
    return do_local_print(A(agent), params, update_fn, cancel_fn, true);
}

EXPORT int bambu_network_start_sdcard_print(void* agent, PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn)
{
    return do_local_print(A(agent), params, update_fn, cancel_fn, false);
}

// Puts the file on the printer's storage (also Studio's check of the access code,
// with project_name "verify_job").
EXPORT int bambu_network_start_send_gcode_to_sdcard(void* agent, PrintParams p, OnUpdateStatusFn update_fn,
                                                    WasCancelledFn cancel_fn, OnWaitFn)
{
    std::string name;
    if (p.project_name == "verify_job") name = "verify_job";
    else if (!p.dst_file.empty()) name = remote_name(p.dst_file);
    else name = remote_name(p.project_name.empty() ? (p.task_name.empty() ? p.filename : p.task_name) : p.project_name);
    std::string path = name == "verify_job" ? name : ftp_path(p, name);
    std::string err;
    int r = ftps_upload(p.dev_ip, p.username.empty() ? "bblp" : p.username, p.password, p.filename, path,
                        [&](int pct) {
                            if (update_fn) update_fn(PrintingStageUpload, pct, std::to_string(pct) + "%");
                            return !(cancel_fn && cancel_fn());
                        },
                        err);
    if (r == CURLE_ABORTED_BY_CALLBACK) return BAMBU_NETWORK_ERR_CANCELED;
    if (r != 0) return BAMBU_NETWORK_ERR_PRINT_SG_UPLOAD_FTP_FAILED;
    if (update_fn) update_fn(PrintingStageFinished, 0, "3");
    return 0;
}

// ── exports: the printer file transfer (Studio calls these without checking) ─

extern "C" {
struct ft_job_result { int ec; int resp_ec; const char* json; const void* bin; uint32_t bin_size; };
struct ft_job_msg { int kind; const char* json; };
}
enum { FT_OK = 0, FT_EINVAL = -1, FT_EIO = -3 };
typedef void (*ft_status_cb)(void*, int, int, int, const char*);
typedef void (*ft_conn_cb)(void*, int, int, const char*);
typedef void (*ft_result_cb)(void*, ft_job_result);
typedef void (*ft_msg_cb)(void*, ft_job_msg);

EXPORT int ft_abi_version() { return 1; }
EXPORT void ft_free(void* p) { free(p); }
EXPORT void ft_job_result_destroy(ft_job_result*) {}
EXPORT void ft_job_msg_destroy(ft_job_msg*) {}
EXPORT int ft_tunnel_create(const char*, void** out) { if (out) *out = nullptr; return FT_EIO; }
EXPORT void ft_tunnel_retain(void*) {}
EXPORT void ft_tunnel_release(void*) {}
EXPORT int ft_tunnel_start_connect(void*, ft_conn_cb, void*) { return FT_EIO; }
EXPORT int ft_tunnel_sync_connect(void*) { return FT_EIO; }
EXPORT int ft_tunnel_set_status_cb(void*, ft_status_cb, void*) { return FT_EINVAL; }
EXPORT int ft_tunnel_shutdown(void*) { return FT_OK; }
EXPORT int ft_job_create(const char*, void** out) { if (out) *out = nullptr; return FT_EIO; }
EXPORT void ft_job_retain(void*) {}
EXPORT void ft_job_release(void*) {}
EXPORT int ft_job_set_result_cb(void*, ft_result_cb, void*) { return FT_EINVAL; }
EXPORT int ft_job_get_result(void*, uint32_t, ft_job_result* r) { if (r) memset(r, 0, sizeof *r); return FT_EIO; }
EXPORT int ft_tunnel_start_job(void*, void*) { return FT_EIO; }
EXPORT int ft_job_cancel(void*) { return FT_OK; }
EXPORT int ft_job_set_msg_cb(void*, ft_msg_cb, void*) { return FT_EINVAL; }
EXPORT int ft_job_try_get_msg(void*, ft_job_msg* m) { if (m) memset(m, 0, sizeof *m); return FT_EIO; }
EXPORT int ft_job_get_msg(void*, uint32_t, ft_job_msg* m) { if (m) memset(m, 0, sizeof *m); return FT_EIO; }
