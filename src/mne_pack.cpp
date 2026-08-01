// Pack files: read the index, write an archive from a folder.

#include "mnemosyne.h"
#include "mne_internal.hpp"

#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace mne {

std::string normalize_path(const char *p);

bool load_pack_index(Pack *p, std::string *err) {
    PackHeader h{};
    if (fread(&h, 1, sizeof(h), p->fp) != sizeof(h)) { if (err) *err = "truncated header"; return false; }
    if (std::memcmp(h.magic, PACK_MAGIC, 8) != 0) { if (err) *err = "not a pack file"; return false; }
    if (h.version > PACK_VERSION) { if (err) *err = "pack is newer than this build"; return false; }

    p->entries.resize(h.entry_count);
    if (h.entry_count &&
        fread(p->entries.data(), sizeof(PackEntry), h.entry_count, p->fp) != h.entry_count) {
        if (err) *err = "truncated index";
        return false;
    }
    p->names.resize((size_t)h.names_size);
    if (h.names_size) {
        if (fseek(p->fp, (long)h.names_offset, SEEK_SET) != 0 ||
            fread(&p->names[0], 1, p->names.size(), p->fp) != p->names.size()) {
            if (err) *err = "truncated name table";
            return false;
        }
    }
    // The reader binary searches the index, so a hand written or corrupted pack
    // with an unsorted index would silently miss files. Check it once here.
    for (size_t i = 1; i < p->entries.size(); ++i)
        if (p->entries[i - 1].id > p->entries[i].id) { if (err) *err = "index is not sorted"; return false; }
    for (const PackEntry &e : p->entries)
        if ((size_t)e.name_offset + e.name_length > p->names.size()) {
            if (err) *err = "name table entry out of range";
            return false;
        }
    return true;
}

namespace {

void walk(const std::string &root, const std::string &rel, std::vector<std::string> &out) {
    std::string dir = rel.empty() ? root : root + "/" + rel;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> names;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        names.push_back(n);
    }
    closedir(d);
    // Sorted so a pack built twice from the same tree is byte identical -
    // reproducible builds matter more than a few microseconds here.
    std::sort(names.begin(), names.end());
    for (const std::string &n : names) {
        std::string child = rel.empty() ? n : rel + "/" + n;
        struct stat st;
        if (stat((root + "/" + child).c_str(), &st) != 0) continue;
        if ((st.st_mode & S_IFMT) == S_IFDIR) walk(root, child, out);
        else if ((st.st_mode & S_IFMT) == S_IFREG) out.push_back(child);
    }
}

} // namespace
} // namespace mne

using namespace mne;

extern "C" {

mne_result mne_pack_write(const char *out_path, const char *root_dir, char *err, size_t err_size) {
    auto fail = [&](const char *msg) {
        if (err && err_size) std::snprintf(err, err_size, "%s", msg);
        return MNE_ERR_IO;
    };
    if (!out_path || !root_dir) return MNE_ERR_INVALID_ARG;

    std::vector<std::string> files;
    walk(root_dir, "", files);
    if (files.empty()) return fail("no files found under the root directory");

    struct Item { mne_id id; std::string name; std::string disk; uint64_t size; };
    std::vector<Item> items;
    items.reserve(files.size());
    for (const std::string &f : files) {
        std::string norm = normalize_path(f.c_str());
        struct stat st;
        std::string disk = std::string(root_dir) + "/" + f;
        if (stat(disk.c_str(), &st) != 0) continue;
        items.push_back(Item{ mne_id_from_path(norm.c_str()), norm, disk, (uint64_t)st.st_size });
    }
    std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return a.id < b.id; });
    for (size_t i = 1; i < items.size(); ++i)
        if (items[i - 1].id == items[i].id)
            return fail("two files hash to the same id - rename one of them");

    std::string names;
    std::vector<PackEntry> entries(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        entries[i].id = items[i].id;
        entries[i].size = items[i].size;
        entries[i].name_offset = (uint32_t)names.size();
        entries[i].name_length = (uint32_t)items[i].name.size();
        names += items[i].name;
    }

    PackHeader h{};
    std::memcpy(h.magic, PACK_MAGIC, 8);
    h.version = PACK_VERSION;
    h.entry_count = (uint32_t)entries.size();
    h.names_offset = sizeof(PackHeader) + sizeof(PackEntry) * entries.size();
    h.names_size = names.size();
    h.data_offset = h.names_offset + h.names_size;

    uint64_t cursor = h.data_offset;
    for (size_t i = 0; i < entries.size(); ++i) {
        entries[i].offset = cursor;
        cursor += entries[i].size;
    }

    // Write to a temp file and rename, so an interrupted build never leaves a
    // half written pack that mounts and then fails halfway through a level.
    std::string tmp = std::string(out_path) + ".tmp";
    FILE *out = fopen(tmp.c_str(), "wb");
    if (!out) return fail("cannot create the output file");

    bool ok = fwrite(&h, 1, sizeof(h), out) == sizeof(h);
    if (ok && !entries.empty())
        ok = fwrite(entries.data(), sizeof(PackEntry), entries.size(), out) == entries.size();
    if (ok && !names.empty()) ok = fwrite(names.data(), 1, names.size(), out) == names.size();

    std::vector<uint8_t> buf(1 << 20);
    for (size_t i = 0; ok && i < items.size(); ++i) {
        FILE *in = fopen(items[i].disk.c_str(), "rb");
        if (!in) { ok = false; break; }
        uint64_t left = items[i].size;
        while (left) {
            size_t want = left < buf.size() ? (size_t)left : buf.size();
            size_t got = fread(buf.data(), 1, want, in);
            if (got != want || fwrite(buf.data(), 1, got, out) != got) { ok = false; break; }
            left -= got;
        }
        fclose(in);
    }
    if (ok) ok = fflush(out) == 0;
    fclose(out);
    if (!ok) { remove(tmp.c_str()); return fail("write failed"); }
    if (rename(tmp.c_str(), out_path) != 0) { remove(tmp.c_str()); return fail("rename failed"); }
    return MNE_OK;
}

uint32_t mne_pack_list(const char *pack_path, const char **out, uint32_t max) {
    static std::vector<std::string> storage;
    if (!pack_path) return 0;
    Pack p;
    p.path = pack_path;
    p.fp = fopen(pack_path, "rb");
    if (!p.fp) return 0;
    std::string err;
    bool ok = load_pack_index(&p, &err);
    fclose(p.fp);
    p.fp = nullptr;
    if (!ok) return 0;

    storage.clear();
    storage.reserve(p.entries.size());
    for (const PackEntry &e : p.entries)
        storage.push_back(std::string(p.names.data() + e.name_offset, e.name_length));
    std::sort(storage.begin(), storage.end());
    if (out)
        for (uint32_t i = 0; i < storage.size() && i < max; ++i) out[i] = storage[i].c_str();
    return (uint32_t)storage.size();
}

} // extern "C"
