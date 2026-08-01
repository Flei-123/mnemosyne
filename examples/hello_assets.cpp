// The whole library in one screen: mount, register a loader, ask for a file.
//
//   ./build/hello_assets [directory]

#include "mnemosyne.h"
#include <cstdio>
#include <cstring>
#include <string>

// Your asset type. Mnemosyne never looks inside it.
struct Blob { std::string bytes; };

static mne_result blob_load(const char *path, const void *data, size_t size,
                            void **out, void *user) {
    (void)path; (void)user;
    Blob *b = new Blob();
    b->bytes.assign((const char *)data, size);
    *out = b;
    return MNE_OK;
}
static void blob_free(void *o, void *user) { (void)user; delete (Blob *)o; }
static size_t blob_size(const void *o, void *user) { (void)user; return ((const Blob *)o)->bytes.size(); }

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";

    mne_config cfg{};
    cfg.watch_files = 1;                 // pick up edits without restarting
    cfg.memory_budget = 64u * 1024 * 1024;
    mne_registry *r = mne_create(&cfg);

    mne_type_desc blob{};
    blob.name = "blob";
    blob.extensions = "txt,json,cfg,md";
    blob.load = blob_load;
    blob.free_object = blob_free;
    blob.size_of = blob_size;
    mne_register_type(r, &blob);

    if (mne_mount_dir(r, dir, 0) != MNE_OK) {
        std::printf("cannot mount %s: %s\n", dir, mne_last_error(r));
        return 1;
    }

    const char *want = argc > 2 ? argv[2] : "README.md";
    mne_asset a = mne_load(r, want);
    if (mne_wait(r, a) != MNE_STATE_READY) {
        std::printf("%s: %s\n", want, mne_error_of(r, a));
        mne_destroy(r);
        return 1;
    }

    Blob *b = (Blob *)mne_get(r, a);
    std::printf("%s -> %zu bytes, id %016llx, version %u\n",
                mne_path_of(r, a), b->bytes.size(),
                (unsigned long long)mne_id_of(r, a), mne_version_of(r, a));

    mne_stats st{};
    mne_get_stats(r, &st);
    std::printf("tracked %u, resident %u, %llu bytes\n",
                st.tracked, st.resident, (unsigned long long)st.bytes_resident);

    mne_release(r, a);
    mne_destroy(r);
    return 0;
}
