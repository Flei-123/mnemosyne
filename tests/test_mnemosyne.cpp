// Mnemosyne: identity, mounts, packs, threading, hot reload, budget.
//
//   ./build/test_mnemosyne

#include "mnemosyne.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <sys/stat.h>

static int g_fail = 0, g_pass = 0;
#define CHECK(cond, ...) do { \
    if (cond) { ++g_pass; } \
    else { ++g_fail; std::printf("  FAIL "); std::printf(__VA_ARGS__); std::printf("\n"); } \
} while (0)

// ---- a trivial asset type: the file's bytes, uppercased ------------------

struct Text {
    std::string body;
    int         finalized = 0;
};

static std::atomic<int> g_loads{ 0 }, g_frees{ 0 }, g_finals{ 0 };

static mne_result text_load(const char *path, const void *bytes, size_t size,
                            void **out, void *user) {
    (void)path; (void)user;
    if (size >= 4 && std::memcmp(bytes, "BAD!", 4) == 0) return MNE_ERR_FORMAT;
    Text *t = new Text();
    t->body.assign((const char *)bytes, size);
    for (char &c : t->body) if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    ++g_loads;
    *out = t;
    return MNE_OK;
}
static mne_result text_finalize(void *object, void *user) {
    (void)user;
    ((Text *)object)->finalized = 1;
    ++g_finals;
    return MNE_OK;
}
static void text_free(void *object, void *user) {
    (void)user;
    delete (Text *)object;
    ++g_frees;
}
static size_t text_size(const void *object, void *user) {
    (void)user;
    return ((const Text *)object)->body.size() + sizeof(Text);
}

static void write_file(const std::string &path, const std::string &body) {
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return;
    fwrite(body.data(), 1, body.size(), f);
    fclose(f);
}

static mne_type_desc text_type() {
    mne_type_desc d{};
    d.name = "text";
    d.extensions = "txt,md";
    d.load = text_load;
    d.finalize = text_finalize;
    d.free_object = text_free;
    d.size_of = text_size;
    return d;
}

int main() {
    const std::string root = "/tmp/mne_test";
    const std::string modroot = "/tmp/mne_test_mod";
    system(("rm -rf " + root + " " + modroot).c_str());
    mkdir(root.c_str(), 0755);
    mkdir((root + "/sub").c_str(), 0755);
    mkdir(modroot.c_str(), 0755);
    write_file(root + "/hello.txt", "hello world");
    write_file(root + "/sub/deep.txt", "deep");
    write_file(root + "/broken.txt", "BAD!nope");
    write_file(modroot + "/hello.txt", "modded");

    // ---- 1. identity -----------------------------------------------------
    std::printf("identity\n");
    CHECK(mne_id_from_path("a/b.txt") == mne_id_from_path("a/./b.txt"),
          "'./' must not change the id");
    CHECK(mne_id_from_path("a/b.txt") == mne_id_from_path("a\\b.txt"),
          "a backslash path must give the same id");
    CHECK(mne_id_from_path("a/b.txt") == mne_id_from_path("x/../a/b.txt"),
          "'..' must collapse");
    CHECK(mne_id_from_path("a/b.txt") == mne_id_from_path("/a/b.txt"),
          "a leading slash must be ignored");
    CHECK(mne_id_from_path("a/b.txt") != mne_id_from_path("a/B.txt"),
          "case must matter - Linux is case sensitive");
    CHECK(mne_id_from_path("") == MNE_INVALID_ID, "an empty path must not get an id");
    // The id is part of the pack format, so it must never drift. Pin the value.
    CHECK(mne_id_from_path("models/crate.glb") == 0x8d20388d7f142434ULL,
          "the path hash changed - every existing pack file just broke (%016llx)",
          (unsigned long long)mne_id_from_path("models/crate.glb"));

    char buf[128];
    mne_normalize_path("./a//b/../c.txt", buf, sizeof(buf));
    CHECK(std::strcmp(buf, "a/c.txt") == 0, "normalise gave '%s', expected 'a/c.txt'", buf);

    // ---- 2. mounts, priority, reading ------------------------------------
    std::printf("mounts\n");
    mne_config cfg{};
    cfg.worker_threads = 1;              // deterministic: everything in mne_poll
    mne_registry *r = mne_create(&cfg);
    CHECK(r != nullptr, "create failed");
    { mne_type_desc _td = text_type(); CHECK(mne_register_type(r, &_td) == MNE_OK, "register_type failed"); }

    CHECK(mne_mount_dir(r, root.c_str(), 0) == MNE_OK, "mount failed");
    CHECK(mne_mount_dir(r, "/tmp/definitely_not_here", 0) != MNE_OK,
          "mounting a missing directory reported success");
    CHECK(mne_exists(r, "hello.txt") == 1, "exists() cannot see the file");
    CHECK(mne_exists(r, "nope.txt") == 0, "exists() invented a file");

    size_t need = mne_read_file(r, "hello.txt", nullptr, 0);
    CHECK(need == 11, "read_file reported %zu bytes, expected 11", need);
    std::vector<char> raw(need + 1, 0);
    mne_read_file(r, "hello.txt", raw.data(), raw.size());
    CHECK(std::string(raw.data(), need) == "hello world", "read_file returned the wrong bytes");

    // ---- 3. loading ------------------------------------------------------
    std::printf("loading\n");
    mne_asset a = mne_load(r, "hello.txt");
    CHECK(a != MNE_INVALID_ASSET, "load returned no handle");
    CHECK(mne_state_of(r, a) == MNE_STATE_PENDING, "a fresh load should be pending");
    CHECK(mne_get(r, a) == nullptr, "get() returned an object before it was ready");
    CHECK(mne_wait(r, a) == MNE_STATE_READY, "the asset never became ready: %s",
          mne_error_of(r, a));

    Text *t = (Text *)mne_get(r, a);
    CHECK(t != nullptr && t->body == "HELLO WORLD", "the loader output is wrong");
    CHECK(t->finalized == 1, "the finaliser did not run");
    CHECK(mne_version_of(r, a) == 1, "version should be 1 after the first load");
    CHECK(std::strcmp(mne_path_of(r, a), "hello.txt") == 0, "path_of is wrong");

    // the same path twice is one load and the same handle
    int loads_before = g_loads;
    mne_asset a2 = mne_load(r, "./hello.txt");
    CHECK(a2 == a, "the same file gave two different handles");
    CHECK(g_loads == loads_before, "the file was read twice");
    mne_release(r, a2);

    CHECK(mne_find(r, mne_id_from_path("hello.txt")) == a, "find by id failed");
    CHECK(mne_id_of(r, a) == mne_id_from_path("hello.txt"), "id_of disagrees with the hash");

    // subdirectories and a missing file
    mne_asset deep = mne_load(r, "sub/deep.txt");
    CHECK(mne_wait(r, deep) == MNE_STATE_READY, "a file in a subdirectory did not load");
    mne_asset gone = mne_load(r, "nope.txt");
    CHECK(mne_wait(r, gone) == MNE_STATE_MISSING, "a missing file did not report MISSING");
    CHECK(std::strlen(mne_error_of(r, gone)) > 0, "a missing file has no error message");

    // a loader that refuses the bytes
    mne_asset bad = mne_load(r, "broken.txt");
    CHECK(mne_wait(r, bad) == MNE_STATE_FAILED, "a rejected file did not report FAILED");
    CHECK(mne_get(r, bad) == nullptr, "a failed asset still returns an object");

    // an unknown extension is a clear failure, not a crash
    write_file(root + "/thing.weird", "x");
    mne_asset weird = mne_load(r, "thing.weird");
    CHECK(mne_state_of(r, weird) == MNE_STATE_FAILED, "an unknown extension should fail");
    CHECK(std::strstr(mne_error_of(r, weird), "weird") != nullptr,
          "the error should name the extension, it says '%s'", mne_error_of(r, weird));

    // ---- 4. mod priority --------------------------------------------------
    std::printf("priority\n");
    CHECK(mne_mount_dir(r, modroot.c_str(), 10) == MNE_OK, "mounting the mod failed");
    char where[256];
    mne_resolve(r, "hello.txt", where, sizeof(where));
    CHECK(std::strstr(where, "mne_test_mod") != nullptr,
          "the higher priority mount did not win: %s", where);
    mne_reload(r, a);
    CHECK(mne_wait(r, a) == MNE_STATE_READY, "reload after mounting the mod failed");
    t = (Text *)mne_get(r, a);
    CHECK(t && t->body == "MODDED", "the mod's copy was not used after a reload");
    CHECK(mne_version_of(r, a) == 2, "the version did not move on reload");
    mne_unmount_all(r);
    mne_mount_dir(r, root.c_str(), 0);
    mne_reload(r, a);
    mne_wait(r, a);

    // ---- 5. dependencies --------------------------------------------------
    std::printf("dependencies\n");
    write_file(root + "/material.txt", "mat");
    mne_asset mat = mne_load(r, "material.txt");
    mne_wait(r, mat);
    CHECK(mne_add_dependency(r, mat, a) == MNE_OK, "declaring a dependency failed");
    CHECK(mne_add_dependency(r, a, mat) != MNE_OK, "a dependency cycle was accepted");
    CHECK(mne_add_dependency(r, mat, mat) != MNE_OK, "an asset may not depend on itself");
    uint32_t mat_version = mne_version_of(r, mat);
    mne_reload(r, a);
    mne_wait(r, a);
    mne_poll(r);
    mne_wait(r, mat);
    CHECK(mne_version_of(r, mat) > mat_version,
          "reloading a dependency did not reload the dependent");

    // ---- 6. hot reload ----------------------------------------------------
    std::printf("hot reload\n");
    mne_destroy(r);
    mne_config wcfg{};
    wcfg.worker_threads = 1;
    wcfg.watch_files = 1;
    r = mne_create(&wcfg);
    ({ mne_type_desc _td = text_type(); mne_register_type(r, &_td); });
    mne_mount_dir(r, root.c_str(), 0);
    mne_asset live = mne_load(r, "hello.txt");
    CHECK(mne_wait(r, live) == MNE_STATE_READY, "the watched asset did not load");
    uint32_t v0 = mne_version_of(r, live);
    CHECK(mne_poll(r) == 0, "an unchanged file triggered a reload");

    // mtime has one second resolution, so the file has to look genuinely older
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    write_file(root + "/hello.txt", "changed on disk");
    mne_poll(r);
    CHECK(mne_wait(r, live) == MNE_STATE_READY, "the reloaded asset is not ready");
    mne_poll(r);
    t = (Text *)mne_get(r, live);
    CHECK(t && t->body == "CHANGED ON DISK", "hot reload did not pick up the new bytes ('%s')",
          t ? t->body.c_str() : "null");
    CHECK(mne_version_of(r, live) > v0, "hot reload did not bump the version");
    CHECK(live == mne_find(r, mne_id_from_path("hello.txt")),
          "the handle changed across a hot reload - it must not");

    // ---- 7. budget and eviction -------------------------------------------
    std::printf("budget\n");
    for (int i = 0; i < 20; ++i)
        write_file(root + "/bulk" + std::to_string(i) + ".txt", std::string(200, 'x'));
    mne_set_budget(r, 1024);
    std::vector<mne_asset> bulk;
    for (int i = 0; i < 20; ++i) {
        mne_asset h = mne_load(r, ("bulk" + std::to_string(i) + ".txt").c_str());
        mne_wait(r, h);
        mne_release(r, h);           // nothing pinned
        bulk.push_back(h);
    }
    mne_poll(r);
    mne_stats st{};
    mne_get_stats(r, &st);
    CHECK(st.bytes_resident <= 1024, "eviction left %llu bytes resident, budget is 1024",
          (unsigned long long)st.bytes_resident);
    CHECK(st.evictions > 0, "nothing was evicted despite being over budget");
    CHECK(st.tracked >= 20, "evicted assets should stay tracked, not vanish");

    // an evicted asset loads again on demand, with the same handle
    mne_asset first = bulk[0];
    CHECK(mne_state_of(r, first) == MNE_STATE_UNLOADED || mne_state_of(r, first) == MNE_STATE_READY,
          "an evicted asset is in a strange state");
    mne_asset again = mne_load(r, "bulk0.txt");
    CHECK(again == first, "reloading an evicted asset changed its handle");
    CHECK(mne_wait(r, again) == MNE_STATE_READY, "an evicted asset did not come back");
    mne_release(r, again);

    // a referenced asset is never evicted
    mne_set_budget(r, 1);
    mne_asset pinned = mne_load(r, "hello.txt");
    mne_wait(r, pinned);
    mne_poll(r);
    CHECK(mne_state_of(r, pinned) == MNE_STATE_READY,
          "a referenced asset was evicted - refcounts must win over the budget");
    mne_set_budget(r, 0);

    // ---- 8. trim -----------------------------------------------------------
    // Load a few unreferenced assets first: the budget pass above already
    // evicted everything it could, so trim would otherwise have nothing to do
    // and the test would pass or fail by accident.
    for (int i = 0; i < 3; ++i) {
        mne_asset h = mne_load(r, ("bulk" + std::to_string(i) + ".txt").c_str());
        mne_wait(r, h);
        mne_release(r, h);
    }
    uint32_t trimmed = mne_trim(r);
    CHECK(trimmed > 0, "trim freed nothing");
    CHECK(mne_state_of(r, pinned) == MNE_STATE_READY, "trim dropped a referenced asset");
    mne_destroy(r);
    CHECK(g_frees > 0, "nothing was ever freed");

    // ---- 9. pack files -----------------------------------------------------
    std::printf("packs\n");
    const std::string pack = "/tmp/mne_test.mnp";
    char perr[256] = { 0 };
    CHECK(mne_pack_write(pack.c_str(), root.c_str(), perr, sizeof(perr)) == MNE_OK,
          "pack build failed: %s", perr);
    uint32_t count = mne_pack_list(pack.c_str(), nullptr, 0);
    CHECK(count > 3, "the pack only has %u entries", count);
    std::vector<const char *> names(count);
    mne_pack_list(pack.c_str(), names.data(), count);
    bool found_deep = false;
    for (uint32_t i = 0; i < count; ++i)
        if (std::strcmp(names[i], "sub/deep.txt") == 0) found_deep = true;
    CHECK(found_deep, "the pack lost the subdirectory path");

    // building twice must produce identical bytes, or every patch ships the
    // whole archive again
    const std::string pack2 = "/tmp/mne_test2.mnp";
    mne_pack_write(pack2.c_str(), root.c_str(), perr, sizeof(perr));
    size_t s1 = mne_read_file(nullptr, nullptr, nullptr, 0);   // no registry needed below
    (void)s1;
    {
        FILE *f1 = fopen(pack.c_str(), "rb"), *f2 = fopen(pack2.c_str(), "rb");
        CHECK(f1 && f2, "cannot reopen the packs");
        std::string b1, b2;
        char chunk[4096];
        size_t n;
        while ((n = fread(chunk, 1, sizeof(chunk), f1)) > 0) b1.append(chunk, n);
        while ((n = fread(chunk, 1, sizeof(chunk), f2)) > 0) b2.append(chunk, n);
        fclose(f1); fclose(f2);
        CHECK(b1 == b2, "two packs built from the same tree differ");
    }

    // read through the pack with the folder unmounted
    mne_config pcfg{};
    pcfg.worker_threads = 1;
    r = mne_create(&pcfg);
    ({ mne_type_desc _td = text_type(); mne_register_type(r, &_td); });
    CHECK(mne_mount_pack(r, pack.c_str(), 0) == MNE_OK, "mounting the pack failed: %s",
          mne_last_error(r));
    CHECK(mne_exists(r, "sub/deep.txt") == 1, "the packed file is not visible");
    mne_asset packed = mne_load(r, "sub/deep.txt");
    CHECK(mne_wait(r, packed) == MNE_STATE_READY, "loading from the pack failed: %s",
          mne_error_of(r, packed));
    t = (Text *)mne_get(r, packed);
    CHECK(t && t->body == "DEEP", "the pack returned the wrong bytes");

    // a folder mounted above the pack overrides it - the patching story
    mne_mount_dir(r, modroot.c_str(), 5);
    mne_resolve(r, "hello.txt", where, sizeof(where));
    CHECK(std::strstr(where, "mne_test_mod") != nullptr,
          "a directory did not override the pack: %s", where);

    CHECK(mne_mount_pack(r, "/tmp/definitely_not_a_pack", 0) != MNE_OK,
          "mounting a nonexistent pack reported success");
    write_file("/tmp/mne_garbage.mnp", "this is not a pack file at all");
    CHECK(mne_mount_pack(r, "/tmp/mne_garbage.mnp", 0) != MNE_OK,
          "mounting garbage as a pack reported success");
    mne_destroy(r);

    // ---- 10. threading ------------------------------------------------------
    std::printf("threading\n");
    mne_config tcfg{};
    tcfg.worker_threads = 4;
    r = mne_create(&tcfg);
    ({ mne_type_desc _td = text_type(); mne_register_type(r, &_td); });
    mne_mount_dir(r, root.c_str(), 0);

    std::vector<mne_asset> many;
    for (int i = 0; i < 20; ++i) many.push_back(mne_load(r, ("bulk" + std::to_string(i) + ".txt").c_str()));
    // hammer the same asset from several threads while it loads
    std::atomic<int> ok{ 0 };
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i)
        threads.emplace_back([&] {
            for (int k = 0; k < 200; ++k) {
                mne_asset h = mne_load(r, "hello.txt");
                if (h != MNE_INVALID_ASSET) ++ok;
                mne_release(r, h);
            }
        });
    for (auto &th : threads) th.join();
    CHECK(ok == 800, "concurrent loads returned %d handles, expected 800", (int)ok.load());

    for (mne_asset h : many) mne_wait(r, h);
    int ready = 0;
    for (mne_asset h : many) if (mne_state_of(r, h) == MNE_STATE_READY) ++ready;
    CHECK(ready == 20, "only %d of 20 threaded loads finished", ready);
    mne_get_stats(r, &st);
    CHECK(st.cache_hits > 700, "the cache did not absorb the repeated loads (%llu hits)",
          (unsigned long long)st.cache_hits);
    mne_destroy(r);

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
