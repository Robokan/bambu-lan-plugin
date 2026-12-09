#!/bin/sh
# Builds the plugin (libbambu_networking.so) and the camera library (libBambuSource.so)
# for this machine.  Needs g++, and the OpenSSL and libcurl development headers
# (Debian/Ubuntu: sudo apt install g++ libssl-dev libcurl4-openssl-dev).
set -e
cd "$(dirname "$0")"
mkdir -p build
g++ -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -Wall \
    -o build/libbambu_networking.so src/bambu_lan_plugin.cpp -lssl -lcrypto -lcurl -lpthread
g++ -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -Wall \
    -o build/libBambuSource.so src/bambu_source.cpp -lssl -lcrypto
g++ -std=c++17 -O1 -o build/test-plugin test/harness.cpp -ldl -lpthread
g++ -std=c++17 -O1 -o build/test-camera test/camera.cpp -ldl
echo "built: $(pwd)/build"
