// Shared internals. Not a public header.
#ifndef MNE_INTERNAL_HPP
#define MNE_INTERNAL_HPP

#include "mnemosyne.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace mne {

// ---- pack format ---------------------------------------------------------
//
// Flat, sorted by id, stored uncompressed. Uncompressed on purpose: the runtime
// then needs no decompressor, a memory mapped read is possible later, and the
// installer's own compression handles the download size anyway.

#pragma pack(push, 1)
struct PackHeader {
    char     magic[8];      // "MNEPACK1"
    uint32_t version;
    uint32_t entry_count;
    uint64_t names_offset;
    uint64_t names_size;
    uint64_t data_offset;
};
struct PackEntry {
    uint64_t id;            // mne_id of the normalised path
    uint64_t offset;        // absolute in the file
    uint64_t size;
    uint32_t name_offset;   // into the names blob
    uint32_t name_length;
};
#pragma pack(pop)

static const char PACK_MAGIC[8] = { 'M','N','E','P','A','C','K','1' };
static const uint32_t PACK_VERSION = 1;

// ---- mount table ---------------------------------------------------------

struct Pack {
    std::string            path;
    std::vector<PackEntry> entries;   // sorted by id
    std::string            names;
    FILE                  *fp = nullptr;
    std::mutex             io;        // one file handle, many readers
};

struct Mount {
    bool     is_pack = false;
    int      priority = 0;
    uint32_t order = 0;               // tie break: later mount wins
    std::string dir;
    Pack       *pack = nullptr;
};

// ---- assets --------------------------------------------------------------

struct TypeEntry {
    std::string     name;
    std::vector<std::string> extensions;
    mne_load_fn     load = nullptr;
    mne_finalize_fn finalize = nullptr;
    mne_free_fn     free_object = nullptr;
    mne_size_fn     size_of = nullptr;
    void           *user = nullptr;
};

struct Asset {
    mne_id      id = 0;
    std::string path;
    std::string error;
    uint32_t    generation = 1;
    uint32_t    type = UINT32_MAX;
    uint32_t    version = 0;
    int32_t     refs = 0;
    bool        alive = false;

    mne_state state = MNE_STATE_UNLOADED;
    void     *object = nullptr;
    size_t    bytes = 0;

    void     *staged = nullptr;      // decoded, waiting for the finaliser
    uint64_t  mtime = 0;
    uint64_t  last_used = 0;         // for LRU eviction
    bool      reload_queued = false;

    std::vector<mne_asset> dependents;   // reloaded when this one reloads
};

struct Job {
    uint32_t slot = 0;
    uint32_t generation = 0;
};

} // namespace mne

struct mne_registry {
    mne_config cfg{};

    std::mutex                mutex;      // guards everything below
    std::vector<mne::Asset>   assets;
    std::vector<uint32_t>     free_slots;
    std::unordered_map<mne_id, uint32_t> by_id;
    std::vector<mne::TypeEntry> types;
    std::unordered_map<std::string, uint32_t> ext_to_type;

    std::vector<mne::Mount> mounts;       // sorted, highest priority first
    std::vector<mne::Pack *> packs;
    uint32_t mount_order = 0;

    std::deque<mne::Job>      queue;
    std::condition_variable   work_cv;
    std::condition_variable   done_cv;
    std::vector<std::thread>  workers;
    bool                      shutting_down = false;
    uint32_t                  in_flight = 0;

    uint64_t clock = 0;                   // monotonic tick for LRU
    uint64_t budget = 0;
    uint64_t bytes_resident = 0;
    mne_stats stats{};
    std::string last_error;
};

#endif
