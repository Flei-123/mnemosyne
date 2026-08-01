// mnepack - build and inspect pack files.
//
//   mnepack build <out.mnp> <root_dir>
//   mnepack list  <pack.mnp>

#include "mnemosyne.h"
#include <cstdio>
#include <cstring>
#include <vector>

int main(int argc, char **argv) {
    if (argc >= 4 && std::strcmp(argv[1], "build") == 0) {
        char err[256] = { 0 };
        if (mne_pack_write(argv[2], argv[3], err, sizeof(err)) != MNE_OK) {
            std::printf("build failed: %s\n", err);
            return 1;
        }
        uint32_t n = mne_pack_list(argv[2], nullptr, 0);
        std::printf("wrote %s: %u entries\n", argv[2], n);
        return 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "list") == 0) {
        uint32_t n = mne_pack_list(argv[2], nullptr, 0);
        if (!n) { std::printf("not a pack file, or it is empty\n"); return 1; }
        std::vector<const char *> names(n);
        mne_pack_list(argv[2], names.data(), n);
        for (uint32_t i = 0; i < n; ++i) std::printf("%s\n", names[i]);
        return 0;
    }
    std::printf("usage:\n  mnepack build <out.mnp> <root_dir>\n  mnepack list <pack.mnp>\n");
    return 2;
}
