// Where bytes come from: mounted folders and pack files, searched by priority.
//
// The mount table is the reason a mod, a patch and the shipped game can all
// claim "textures/hero.png" and the right one wins. Priority order is decided
// once, here, instead of being re-implemented by every subsystem that opens a
// file.

#include "mnemosyne.h"
#include "mne_internal.hpp"

#include <algorithm>
#include <cstring>
#include <sys/stat.h>

namespace mne {

std::string normalize_path(const char *p);

namespace {

bool file_exists(const std::string &p, uint64_t *mtime) {
    struct stat st;
    if (stat(p.c_str(), &st) != 0) return false;
    if ((st.st_mode & S_IFMT) != S_IFREG) return false;
    if (mtime) *mtime = (uint64_t)st.st_mtime;
    return true;
}

const PackEntry *pack_find(const Pack *p, mne_id id) {
    // The index is sorted by id, so this is a binary search - a pack with a
    // hundred thousand entries costs seventeen comparisons, not a hundred
    // thousand string compares.
    size_t lo = 0, hi = p->entries.size();
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (p->entries[mid].id < id) lo = mid + 1;
        else hi = mid;
    }
    if (lo < p->entries.size() && p->entries[lo].id == id) return &p->entries[lo];
    return nullptr;
}

} // namespace

// Sorted highest priority first; ties broken by mount order so a later mount of
// the same priority still wins (that is what "mount my mod after" means).
void sort_mounts(mne_registry *r) {
    std::stable_sort(r->mounts.begin(), r->mounts.end(), [](const Mount &a, const Mount &b) {
        if (a.priority != b.priority) return a.priority > b.priority;
        return a.order > b.order;
    });
}

bool resolve_locked(mne_registry *r, const std::string &norm, std::string *out_desc,
                    std::string *out_disk, Pack **out_pack, const PackEntry **out_entry,
                    uint64_t *out_mtime) {
    mne_id id = 0;
    for (const Mount &m : r->mounts) {
        if (m.is_pack) {
            if (!id) id = mne_id_from_path(norm.c_str());
            const PackEntry *e = pack_find(m.pack, id);
            if (!e) continue;
            // Guard against a hash collision by confirming the stored name.
            std::string stored(m.pack->names.data() + e->name_offset, e->name_length);
            if (stored != norm) continue;
            if (out_desc) *out_desc = m.pack->path + ":" + norm;
            if (out_pack) *out_pack = m.pack;
            if (out_entry) *out_entry = e;
            if (out_mtime) *out_mtime = 0;      // packs are not watched
            return true;
        }
        std::string full = m.dir + "/" + norm;
        uint64_t mt = 0;
        if (!file_exists(full, &mt)) continue;
        if (out_desc) *out_desc = full;
        if (out_disk) *out_disk = full;
        if (out_mtime) *out_mtime = mt;
        if (out_pack) *out_pack = nullptr;
        return true;
    }
    return false;
}

// Reads the whole file into `out`. Called from worker threads, so it takes the
// pack's own io lock rather than the registry lock.
bool read_bytes(mne_registry *r, const std::string &norm, std::vector<uint8_t> &out,
                std::string *err) {
    std::string disk, desc;
    Pack *pack = nullptr;
    const PackEntry *entry = nullptr;
    {
        std::lock_guard<std::mutex> lock(r->mutex);
        if (!resolve_locked(r, norm, &desc, &disk, &pack, &entry, nullptr)) {
            if (err) *err = "not found in any mounted source";
            return false;
        }
    }

    if (pack && entry) {
        std::lock_guard<std::mutex> lock(pack->io);
        if (!pack->fp) { if (err) *err = "pack file is closed"; return false; }
        if (fseek(pack->fp, (long)entry->offset, SEEK_SET) != 0) {
            if (err) *err = "seek failed inside pack";
            return false;
        }
        out.resize((size_t)entry->size);
        if (entry->size && fread(out.data(), 1, out.size(), pack->fp) != out.size()) {
            if (err) *err = "short read inside pack";
            return false;
        }
        return true;
    }

    FILE *f = fopen(disk.c_str(), "rb");
    if (!f) { if (err) *err = "cannot open " + disk; return false; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); if (err) *err = "cannot size " + disk; return false; }
    out.resize((size_t)n);
    size_t got = n ? fread(out.data(), 1, out.size(), f) : 0;
    fclose(f);
    if (got != out.size()) { if (err) *err = "short read on " + disk; return false; }
    return true;
}

// Two variants on purpose: std::mutex is not recursive, and the registry calls
// this from inside a locked section when it stamps a freshly loaded asset.
// Having only the locking one deadlocked the very first load.
uint64_t mtime_locked(mne_registry *r, const std::string &norm) {
    uint64_t mt = 0;
    std::string d;
    if (!resolve_locked(r, norm, nullptr, &d, nullptr, nullptr, &mt)) return 0;
    return mt;
}

uint64_t mtime_of(mne_registry *r, const std::string &norm) {
    std::lock_guard<std::mutex> lock(r->mutex);
    return mtime_locked(r, norm);
}

bool load_pack_index(Pack *p, std::string *err);

} // namespace mne

using namespace mne;

extern "C" {

mne_result mne_mount_dir(mne_registry *r, const char *dir, int priority) {
    if (!r || !dir) return MNE_ERR_INVALID_ARG;
    struct stat st;
    if (stat(dir, &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) {
        std::lock_guard<std::mutex> lock(r->mutex);
        r->last_error = std::string("not a directory: ") + dir;
        return MNE_ERR_NOT_FOUND;
    }
    std::lock_guard<std::mutex> lock(r->mutex);
    Mount m;
    m.is_pack = false;
    m.priority = priority;
    m.order = r->mount_order++;
    m.dir = dir;
    while (!m.dir.empty() && m.dir.back() == '/') m.dir.pop_back();
    r->mounts.push_back(m);
    sort_mounts(r);
    return MNE_OK;
}

mne_result mne_mount_pack(mne_registry *r, const char *pack_path, int priority) {
    if (!r || !pack_path) return MNE_ERR_INVALID_ARG;
    Pack *p = new Pack();
    p->path = pack_path;
    p->fp = fopen(pack_path, "rb");
    std::string err;
    if (!p->fp || !load_pack_index(p, &err)) {
        if (p->fp) fclose(p->fp);
        std::lock_guard<std::mutex> lock(r->mutex);
        r->last_error = std::string("cannot mount ") + pack_path + ": " +
                        (err.empty() ? "cannot open" : err);
        delete p;
        return MNE_ERR_FORMAT;
    }
    std::lock_guard<std::mutex> lock(r->mutex);
    Mount m;
    m.is_pack = true;
    m.priority = priority;
    m.order = r->mount_order++;
    m.pack = p;
    r->packs.push_back(p);
    r->mounts.push_back(m);
    sort_mounts(r);
    return MNE_OK;
}

void mne_unmount_all(mne_registry *r) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(r->mutex);
    r->mounts.clear();
    for (Pack *p : r->packs) {
        if (p->fp) fclose(p->fp);
        delete p;
    }
    r->packs.clear();
}

const char *mne_resolve(mne_registry *r, const char *path, char *out, size_t out_size) {
    if (!r || !path || !out || !out_size) return "";
    std::string norm = normalize_path(path);
    std::string desc;
    {
        std::lock_guard<std::mutex> lock(r->mutex);
        if (!resolve_locked(r, norm, &desc, nullptr, nullptr, nullptr, nullptr)) {
            out[0] = 0;
            return out;
        }
    }
    std::snprintf(out, out_size, "%s", desc.c_str());
    return out;
}

int mne_exists(mne_registry *r, const char *path) {
    if (!r || !path) return 0;
    std::string norm = normalize_path(path);
    std::lock_guard<std::mutex> lock(r->mutex);
    return resolve_locked(r, norm, nullptr, nullptr, nullptr, nullptr, nullptr) ? 1 : 0;
}

size_t mne_read_file(mne_registry *r, const char *path, void *buf, size_t buf_size) {
    if (!r || !path) return 0;
    std::vector<uint8_t> bytes;
    std::string err;
    if (!read_bytes(r, normalize_path(path), bytes, &err)) {
        std::lock_guard<std::mutex> lock(r->mutex);
        r->last_error = err;
        return 0;
    }
    if (buf && buf_size) {
        size_t n = bytes.size() < buf_size ? bytes.size() : buf_size;
        std::memcpy(buf, bytes.data(), n);
    }
    return bytes.size();
}

} // extern "C"
