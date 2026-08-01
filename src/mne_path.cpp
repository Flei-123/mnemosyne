// Path normalisation and identity.
//
// This is the smallest file in the library and the one most worth getting
// right: every id, every cache hit and every pack lookup goes through it. If
// "models/crate.glb" and "models/./crate.glb" produce different ids, the same
// file loads twice and a networked game desyncs on an asset reference.

#include "mnemosyne.h"
#include "mne_internal.hpp"

#include <cstring>
#include <string>
#include <vector>

namespace {

// FNV-1a, 64 bit. Chosen over anything fancier because it has to produce the
// same number on every platform and compiler for the next decade - a hash whose
// value is part of the file format cannot be "improved" later.
uint64_t fnv1a(const char *s, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; ++i) {
        h ^= (uint8_t)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::string normalize(const char *path) {
    if (!path) return std::string();
    std::string in(path);
    for (char &c : in) if (c == '\\') c = '/';       // Windows paths welcome

    // Strip a drive letter or leading slash: asset paths are always relative to
    // a mount point. An absolute path in a scene file is a bug that only shows
    // up on someone else's machine.
    size_t start = 0;
    if (in.size() >= 2 && in[1] == ':') start = 2;
    while (start < in.size() && in[start] == '/') ++start;

    std::vector<std::string> parts;
    std::string cur;
    for (size_t i = start; i <= in.size(); ++i) {
        char c = i < in.size() ? in[i] : '/';
        if (c == '/') {
            if (cur.empty() || cur == ".") { cur.clear(); continue; }
            if (cur == "..") {
                // "a/../b" collapses. A leading ".." has nothing to pop and is
                // dropped rather than allowed to escape the mount root.
                if (!parts.empty()) parts.pop_back();
                cur.clear();
                continue;
            }
            parts.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }

    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out.push_back('/');
        out += parts[i];
    }
    return out;
}

} // namespace

namespace mne {
std::string normalize_path(const char *p) { return normalize(p); }
uint64_t hash_bytes(const char *s, size_t n) { return fnv1a(s, n); }
} // namespace mne

extern "C" {

mne_result mne_normalize_path(const char *path, char *out, size_t out_size) {
    if (!path || !out || out_size == 0) return MNE_ERR_INVALID_ARG;
    std::string n = normalize(path);
    if (n.size() + 1 > out_size) return MNE_ERR_INVALID_ARG;
    std::memcpy(out, n.c_str(), n.size() + 1);
    return MNE_OK;
}

mne_id mne_id_from_path(const char *path) {
    std::string n = normalize(path);
    if (n.empty()) return MNE_INVALID_ID;
    uint64_t h = fnv1a(n.c_str(), n.size());
    return h ? h : 1;              // 0 is reserved for "invalid"
}

} // extern "C"
