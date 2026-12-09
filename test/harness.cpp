// Loads the plugin as Bambu Studio does and exercises the LAN calls against a real
// printer: discovery, a wrong and a right access code, a status report, and the
// small "verify_job" upload Studio makes before each print.  Prints nothing.
//   build/test-plugin build/libbambu_networking.so
// Reads ip and access_code from ~/.config/bambu-print/printer.ini (see tools/bambu-print).
#include <dlfcn.h>
#include <cstdio>
#include <fstream>
#include <regex>
#include <sstream>
#include <thread>
#include <atomic>
#include <mutex>
#include "../src/bambu_networking.hpp"
std::string g_log_folder, g_log_start_time;
using namespace BBL;
template <class T> T fn(void* h, const char* n) { void* p = dlsym(h, n); if (!p) { printf("MISSING %s\n", n); exit(1); } return (T) p; }
int main(int argc, char** argv) {
    void* h = dlopen(argv[1], RTLD_LAZY);
    if (!h) { printf("dlopen: %s\n", dlerror()); return 1; }
    std::ifstream ini(std::string(getenv("HOME")) + "/.config/bambu-print/printer.ini");
    std::stringstream ss; ss << ini.rdbuf(); std::string t = ss.str(); std::smatch m;
    std::regex_search(t, m, std::regex("access_code\\s*=\\s*(\\S+)")); std::string code = m[1];
    printf("version: %s\n", fn<std::string (*)()>(h, "bambu_network_get_version")().c_str());
    void* ag = fn<void* (*)(std::string)>(h, "bambu_network_create_agent")(std::string(argc > 2 ? argv[2] : "/tmp"));
    std::atomic<int> ssdp{0}, msgs{0}, connected{-9}; std::string dev_id, dev_ip, last;
    std::mutex mu;
    fn<int (*)(void*, OnMsgArrivedFn)>(h, "bambu_network_set_on_ssdp_msg_fn")(ag, [&](std::string js) {
        std::lock_guard<std::mutex> lk(mu);
        if (!ssdp++) { std::smatch mm; std::regex_search(js, mm, std::regex("\"dev_id\":\"([^\"]+)\"")); dev_id = mm[1];
            std::regex_search(js, mm, std::regex("\"dev_ip\":\"([^\"]+)\"")); dev_ip = mm[1];
            printf("ssdp: %s\n", std::regex_replace(js, std::regex(dev_id), "<serial>").c_str()); }
    });
    fn<int (*)(void*, OnLocalConnectedFn)>(h, "bambu_network_set_on_local_connect_fn")(ag, [&](int st, std::string, std::string msg) {
        printf("local connect: status %d msg %s\n", st, msg.c_str()); connected = st; });
    fn<int (*)(void*, OnMessageFn)>(h, "bambu_network_set_on_local_message_fn")(ag, [&](std::string, std::string p) {
        std::lock_guard<std::mutex> lk(mu); msgs++; last = p; });
    fn<bool (*)(void*, bool, bool)>(h, "bambu_network_start_discovery")(ag, true, false);
    for (int i = 0; i < 100 && !ssdp; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!ssdp) { printf("no printer found\n"); return 1; }
    // a wrong code first: Studio must hear "5"
    fn<int (*)(void*, std::string, std::string, std::string, std::string, bool)>(h, "bambu_network_connect_printer")(ag, dev_id, dev_ip, "bblp", "00000000", true);
    for (int i = 0; i < 150 && connected == -9; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    connected = -9;
    fn<int (*)(void*, std::string, std::string, std::string, std::string, bool)>(h, "bambu_network_connect_printer")(ag, dev_id, dev_ip, "bblp", code, true);
    for (int i = 0; i < 150 && connected == -9; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (connected != 0) return 1;
    int r = fn<int (*)(void*, std::string, std::string, int, int)>(h, "bambu_network_send_message_to_printer")(ag, dev_id,
        "{\"pushing\":{\"sequence_id\":\"1\",\"command\":\"pushall\",\"version\":1,\"push_target\":1}}", 0, 0);
    printf("pushall sent: %d\n", r);
    for (int i = 0; i < 60 && msgs < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    { std::lock_guard<std::mutex> lk(mu); std::smatch mm; std::regex_search(last, mm, std::regex("\"gcode_state\":\"([^\"]+)\""));
      printf("reports: %d, last %zu bytes, gcode_state %s\n", (int) msgs, last.size(), mm[1].str().c_str()); }
    // Studio's access-code check before a print: upload a small "verify_job" file
    std::string tmp = std::string(argc > 2 ? argv[2] : "/tmp") + "/verify_job.tmp";
    { std::ofstream f(tmp); f << "verify\n"; }
    PrintParams p{}; p.dev_id = dev_id; p.dev_ip = dev_ip; p.username = "bblp"; p.password = code;
    p.project_name = "verify_job"; p.filename = tmp; p.connection_type = "lan";
    r = fn<int (*)(void*, PrintParams, OnUpdateStatusFn, WasCancelledFn, OnWaitFn)>(h, "bambu_network_start_send_gcode_to_sdcard")(ag, p, nullptr, nullptr, nullptr);
    printf("verify_job upload: %d\n", r);
    fn<int (*)(void*)>(h, "bambu_network_disconnect_printer")(ag);
    fn<bool (*)(void*, bool, bool)>(h, "bambu_network_start_discovery")(ag, false, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    fn<int (*)(void*)>(h, "bambu_network_destroy_agent")(ag);
    printf("ssdp messages: %d\n", (int) ssdp);
    return 0;
}
