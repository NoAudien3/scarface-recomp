// extract_xbe <disc image> <out>: default.xbe from the player's Xbox disc image, for build.sh
#include <cstdio>

#include "kernel/disc.h"

int main(int argc, char** argv) {
    if (argc != 3) return std::fprintf(stderr, "usage: extract_xbe <disc image> <out>\n"), 2;
    kernel::Disc disc;
    std::string error;
    std::vector<uint8_t> xbe;
    if (!disc.Open(argv[1], error)) return std::fprintf(stderr, "%s: %s\n", argv[1], error.c_str()), 1;
    if (!disc.Load("default.xbe", xbe)) return std::fprintf(stderr, "%s: no default.xbe\n", argv[1]), 1;
    FILE* f = std::fopen(argv[2], "wb");
    if (!f || std::fwrite(xbe.data(), 1, xbe.size(), f) != xbe.size() || std::fclose(f))
        return std::fprintf(stderr, "cannot write %s\n", argv[2]), 1;
}
