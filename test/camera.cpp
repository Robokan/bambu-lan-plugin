// Plays the printer's camera through the library as Studio's GStreamer source does,
// first with a wrong access code, then the right one, saving the H.264 it gets.
//   build/test-camera build/libBambuSource.so out.h264 [seconds]
// Reads ip and access_code from ~/.config/bambu-print/printer.ini.
#include <dlfcn.h>
#include <unistd.h>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include "../src/BambuTunnel.h"
int main(int argc, char** argv) {
    void* h = dlopen(argv[1], RTLD_NOW);
    if (!h) { printf("dlopen: %s\n", dlerror()); return 1; }
    auto Create = (int (*)(Bambu_Tunnel*, const char*)) dlsym(h, "Bambu_Create");
    auto Open = (int (*)(Bambu_Tunnel)) dlsym(h, "Bambu_Open");
    auto Start = (int (*)(Bambu_Tunnel, bool)) dlsym(h, "Bambu_StartStream");
    auto Info = (int (*)(Bambu_Tunnel, int, Bambu_StreamInfo*)) dlsym(h, "Bambu_GetStreamInfo");
    auto Read = (int (*)(Bambu_Tunnel, Bambu_Sample*)) dlsym(h, "Bambu_ReadSample");
    auto Close = (void (*)(Bambu_Tunnel)) dlsym(h, "Bambu_Close");
    auto Destroy = (void (*)(Bambu_Tunnel)) dlsym(h, "Bambu_Destroy");
    auto Err = (const char* (*)()) dlsym(h, "Bambu_GetLastErrorMsg");
    std::ifstream ini(std::string(getenv("HOME")) + "/.config/bambu-print/printer.ini");
    std::stringstream ss; ss << ini.rdbuf(); std::string t = ss.str(); std::smatch m;
    std::regex_search(t, m, std::regex("access_code\\s*=\\s*(\\S+)")); std::string code = m[1];
    std::regex_search(t, m, std::regex("\\bip\\s*=\\s*(\\S+)")); std::string ip = m[1];
    int secs = argc > 3 ? atoi(argv[3]) : 5;
    for (std::string pass : {std::string("wrongcode"), code}) {
        std::string url = "bambu:///rtsps___bblp:" + pass + "@" + ip + "/streaming/live/1?proto=rtsps&play_start_ms=1";
        Bambu_Tunnel tn = nullptr;
        printf("create %d; ", Create(&tn, url.c_str()));
        int r = Open(tn);
        printf("open (%s code) %d%s%s\n", pass == code ? "right" : "wrong", r, r ? ": " : "", r ? Err() : "");
        if (r) { Destroy(tn); continue; }
        Start(tn, true);
        Bambu_StreamInfo si; Info(tn, 0, &si);
        printf("stream: %dx%d avc %d, sps/pps %d bytes\n", si.format.video.width, si.format.video.height, si.sub_type, si.format_size);
        std::ofstream out(argv[2], std::ios::binary);
        auto t0 = std::chrono::steady_clock::now(); int frames = 0, keys = 0, blocks = 0; unsigned long long first = 0, last = 0;
        while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(secs)) {
            Bambu_Sample s; int rv = Read(tn, &s);
            if (rv == Bambu_would_block) { ++blocks; usleep(33333); continue; }
            if (rv != Bambu_success) { printf("read error %d: %s\n", rv, Err()); break; }
            if (!frames) first = s.decode_time; last = s.decode_time;
            ++frames; keys += (s.flags & f_sync) ? 1 : 0;
            out.write((const char*) s.buffer, s.size);
        }
        printf("%d frames (%d key) in %d s, stream time %.2f s\n", frames, keys, secs, (last - first) / 1e7);
        Close(tn); Destroy(tn);
    }
}
