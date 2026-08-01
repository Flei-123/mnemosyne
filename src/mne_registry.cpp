// The registry: identity, lifetime, threading, hot reload, budget.
//
// Locking rule, and the only one that matters: the registry mutex is never held
// while a loader runs. Loaders are user code that reads files and parses
// formats - holding the lock across one would serialise every other thread
// behind the slowest asset in the game.

#include "mnemosyne.h"
#include "mne_internal.hpp"

#include <algorithm>
#include <cstring>

namespace mne {

std::string normalize_path(const char *p);
bool read_bytes(mne_registry *r, const std::string &norm, std::vector<uint8_t> &out,
                std::string *err);
uint64_t mtime_of(mne_registry *r, const std::string &norm);
uint64_t mtime_locked(mne_registry *r, const std::string &norm);

namespace {

mne_asset pack_handle(uint32_t slot, uint32_t gen) { return (slot + 1) | (gen << 24); }
uint32_t  slot_of(mne_asset a) { return (a & 0x00FFFFFFu) - 1; }
uint32_t  gen_of(mne_asset a) { return a >> 24; }

Asset *resolve(mne_registry *r, mne_asset a) {          // caller holds the lock
    if (a == MNE_INVALID_ASSET) return nullptr;
    uint32_t s = slot_of(a);
    if (s >= r->assets.size()) return nullptr;
    Asset &as = r->assets[s];
    if (!as.alive || as.generation != gen_of(a)) return nullptr;
    return &as;
}

std::string extension_of(const std::string &path) {
    size_t dot = path.find_last_of('.');
    size_t slash = path.find_last_of('/');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return "";
    std::string e = path.substr(dot + 1);
    for (char &c : e) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return e;
}

} // namespace

// Frees the object outside the lock: a free function may call into a GPU API,
// and holding the registry lock there is how a deadlock is built.
void destroy_object(mne_registry *r, uint32_t type, void *object) {
    if (!object || type >= r->types.size()) return;
    const TypeEntry &t = r->types[type];
    if (t.free_object) t.free_object(object, t.user);
}

void enqueue(mne_registry *r, uint32_t slot) {          // caller holds the lock
    Asset &a = r->assets[slot];
    a.state = MNE_STATE_PENDING;
    a.error.clear();
    r->queue.push_back(Job{ slot, a.generation });
    r->in_flight++;
    r->work_cv.notify_one();
}

// Reads and decodes one job. Runs on a worker thread, or inline when the
// registry was created single threaded.
void run_job(mne_registry *r, const Job &job) {
    std::string path;
    uint32_t type = UINT32_MAX;
    {
        std::lock_guard<std::mutex> lock(r->mutex);
        if (job.slot >= r->assets.size()) return;
        Asset &a = r->assets[job.slot];
        if (!a.alive || a.generation != job.generation || a.state != MNE_STATE_PENDING) return;
        path = a.path;
        type = a.type;
    }

    std::vector<uint8_t> bytes;
    std::string err;
    bool got = read_bytes(r, path, bytes, &err);

    void *object = nullptr;
    mne_result lr = MNE_ERR_IO;
    if (got) {
        TypeEntry t;
        {
            std::lock_guard<std::mutex> lock(r->mutex);
            if (type >= r->types.size()) { err = "no loader registered"; }
            else t = r->types[type];
        }
        if (t.load) {
            lr = t.load(path.c_str(), bytes.data(), bytes.size(), &object, t.user);
            if (lr != MNE_OK) {
                err = "loader rejected the file";
                object = nullptr;
            }
        } else if (err.empty()) {
            err = "no loader registered";
        }
    }

    {
        std::lock_guard<std::mutex> lock(r->mutex);
        if (job.slot < r->assets.size()) {
            Asset &a = r->assets[job.slot];
            // The asset may have been released and its slot reused while the
            // loader ran. Then this result belongs to nobody and the object
            // has to be thrown away instead of attached to a stranger.
            if (a.alive && a.generation == job.generation) {
                if (got && object) {
                    a.staged = object;
                    a.mtime = mtime_locked(r, a.path);
                    a.state = MNE_STATE_FINALIZING;
                    object = nullptr;
                } else {
                    a.error = err;
                    a.state = got ? MNE_STATE_FAILED : MNE_STATE_MISSING;
                    r->stats.failed++;
                }
                r->stats.loads++;
            }
        }
        if (r->in_flight) r->in_flight--;
        r->done_cv.notify_all();
    }
    if (object) destroy_object(r, type, object);   // orphaned result
}

void worker_main(mne_registry *r) {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(r->mutex);
            r->work_cv.wait(lock, [&] { return r->shutting_down || !r->queue.empty(); });
            if (r->shutting_down && r->queue.empty()) return;
            job = r->queue.front();
            r->queue.pop_front();
        }
        run_job(r, job);
    }
}

} // namespace mne

using namespace mne;

extern "C" {

mne_registry *mne_create(const mne_config *cfg) {
    mne_registry *r = new mne_registry();
    if (cfg) r->cfg = *cfg;
    if (!r->cfg.max_assets) r->cfg.max_assets = 8192;
    if (!r->cfg.worker_threads) {
        unsigned hw = std::thread::hardware_concurrency();
        r->cfg.worker_threads = hw > 2 ? hw - 1 : 1;
    }
    r->budget = r->cfg.memory_budget;
    r->assets.reserve(64);
    // worker_threads == 1 means "do the work on the calling thread": no threads
    // at all, so tests and single threaded hosts behave deterministically.
    if (r->cfg.worker_threads > 1)
        for (uint32_t i = 0; i < r->cfg.worker_threads; ++i)
            r->workers.emplace_back(worker_main, r);
    return r;
}

void mne_destroy(mne_registry *r) {
    if (!r) return;
    {
        std::lock_guard<std::mutex> lock(r->mutex);
        r->shutting_down = true;
    }
    r->work_cv.notify_all();
    for (std::thread &t : r->workers) if (t.joinable()) t.join();

    // Free everything outside the lock; no other thread can reach us now.
    for (Asset &a : r->assets) {
        if (a.object) destroy_object(r, a.type, a.object);
        if (a.staged) destroy_object(r, a.type, a.staged);
        a.object = a.staged = nullptr;
    }
    for (Pack *p : r->packs) {
        if (p->fp) fclose(p->fp);
        delete p;
    }
    delete r;
}

mne_result mne_register_type(mne_registry *r, const mne_type_desc *desc) {
    if (!r || !desc || !desc->name || !desc->load || !desc->free_object) return MNE_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(r->mutex);

    TypeEntry t;
    t.name = desc->name;
    t.load = desc->load;
    t.finalize = desc->finalize;
    t.free_object = desc->free_object;
    t.size_of = desc->size_of;
    t.user = desc->user;
    if (desc->extensions) {
        std::string all(desc->extensions);
        std::string cur;
        for (size_t i = 0; i <= all.size(); ++i) {
            char c = i < all.size() ? all[i] : ',';
            if (c == ',' || c == ' ') {
                if (!cur.empty()) {
                    for (char &ch : cur) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
                    t.extensions.push_back(cur);
                    cur.clear();
                }
            } else if (c != '.') {
                cur.push_back(c);
            }
        }
    }

    uint32_t index = UINT32_MAX;
    for (uint32_t i = 0; i < r->types.size(); ++i)
        if (r->types[i].name == t.name) { index = i; break; }
    if (index == UINT32_MAX) {
        index = (uint32_t)r->types.size();
        r->types.push_back(t);
    } else {
        r->types[index] = t;          // replacing a stub with the real loader
    }
    for (const std::string &e : t.extensions) r->ext_to_type[e] = index;
    return MNE_OK;
}

void mne_set_budget(mne_registry *r, uint64_t bytes) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(r->mutex);
    r->budget = bytes;
}

// ---------------------------------------------------------------- loading

static mne_asset load_internal(mne_registry *r, const char *path, const char *type_name) {
    if (!r || !path) return MNE_INVALID_ASSET;
    std::string norm = normalize_path(path);
    if (norm.empty()) return MNE_INVALID_ASSET;
    mne_id id = mne_id_from_path(norm.c_str());

    std::lock_guard<std::mutex> lock(r->mutex);

    auto it = r->by_id.find(id);
    if (it != r->by_id.end()) {
        Asset &a = r->assets[it->second];
        a.refs++;
        a.last_used = ++r->clock;
        r->stats.cache_hits++;
        // An asset that was evicted but is still known gets loaded again rather
        // than handed back empty.
        if (a.state == MNE_STATE_UNLOADED) enqueue(r, it->second);
        return pack_handle(it->second, a.generation);
    }

    uint32_t type = UINT32_MAX;
    if (type_name) {
        for (uint32_t i = 0; i < r->types.size(); ++i)
            if (r->types[i].name == type_name) { type = i; break; }
    } else {
        auto e = r->ext_to_type.find(extension_of(norm));
        if (e != r->ext_to_type.end()) type = e->second;
    }

    uint32_t slot;
    if (!r->free_slots.empty()) {
        slot = r->free_slots.back();
        r->free_slots.pop_back();
    } else {
        if (r->assets.size() >= r->cfg.max_assets) {
            r->last_error = "asset table is full";
            return MNE_INVALID_ASSET;
        }
        r->assets.push_back(Asset{});
        slot = (uint32_t)r->assets.size() - 1;
    }

    Asset &a = r->assets[slot];
    uint32_t gen = a.generation ? a.generation : 1;
    a = Asset{};
    a.generation = gen;
    a.id = id;
    a.path = norm;
    a.type = type;
    a.alive = true;
    a.refs = 1;
    a.last_used = ++r->clock;
    r->by_id[id] = slot;
    r->stats.tracked++;

    if (type == UINT32_MAX) {
        a.state = MNE_STATE_FAILED;
        a.error = "no loader for extension '" + extension_of(norm) + "'";
        r->stats.failed++;
    } else {
        enqueue(r, slot);
    }
    return pack_handle(slot, a.generation);
}

mne_asset mne_load(mne_registry *r, const char *path) { return load_internal(r, path, nullptr); }

mne_asset mne_load_as(mne_registry *r, const char *path, const char *type_name) {
    return load_internal(r, path, type_name);
}

void mne_retain(mne_registry *r, mne_asset h) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(r->mutex);
    if (Asset *a = resolve(r, h)) { a->refs++; a->last_used = ++r->clock; }
}

void mne_release(mne_registry *r, mne_asset h) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(r->mutex);
    Asset *a = resolve(r, h);
    if (!a) return;
    if (a->refs > 0) a->refs--;
    // Deliberately NOT freed here. An asset released this frame and asked for
    // again next frame is the single most common pattern in a level stream;
    // freeing eagerly would reload it every time. Eviction is the budget's job.
}

mne_state mne_state_of(mne_registry *r, mne_asset h) {
    if (!r) return MNE_STATE_UNLOADED;
    std::lock_guard<std::mutex> lock(r->mutex);
    Asset *a = resolve(r, h);
    return a ? a->state : MNE_STATE_UNLOADED;
}

void *mne_get(mne_registry *r, mne_asset h) {
    if (!r) return nullptr;
    std::lock_guard<std::mutex> lock(r->mutex);
    Asset *a = resolve(r, h);
    if (!a || a->state != MNE_STATE_READY) return nullptr;
    a->last_used = ++r->clock;
    return a->object;
}

mne_id mne_id_of(mne_registry *r, mne_asset h) {
    if (!r) return MNE_INVALID_ID;
    std::lock_guard<std::mutex> lock(r->mutex);
    Asset *a = resolve(r, h);
    return a ? a->id : MNE_INVALID_ID;
}

mne_asset mne_find(mne_registry *r, mne_id id) {
    if (!r) return MNE_INVALID_ASSET;
    std::lock_guard<std::mutex> lock(r->mutex);
    auto it = r->by_id.find(id);
    if (it == r->by_id.end()) return MNE_INVALID_ASSET;
    return pack_handle(it->second, r->assets[it->second].generation);
}

const char *mne_path_of(mne_registry *r, mne_asset h) {
    if (!r) return "";
    std::lock_guard<std::mutex> lock(r->mutex);
    Asset *a = resolve(r, h);
    return a ? a->path.c_str() : "";
}

const char *mne_error_of(mne_registry *r, mne_asset h) {
    if (!r) return "";
    std::lock_guard<std::mutex> lock(r->mutex);
    Asset *a = resolve(r, h);
    return a ? a->error.c_str() : "";
}

uint32_t mne_version_of(mne_registry *r, mne_asset h) {
    if (!r) return 0;
    std::lock_guard<std::mutex> lock(r->mutex);
    Asset *a = resolve(r, h);
    return a ? a->version : 0;
}

mne_result mne_add_dependency(mne_registry *r, mne_asset dependent, mne_asset dependency) {
    if (!r) return MNE_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(r->mutex);
    Asset *dep = resolve(r, dependency);
    Asset *who = resolve(r, dependent);
    if (!dep || !who) return MNE_ERR_NOT_FOUND;
    if (dependent == dependency) return MNE_ERR_INVALID_ARG;

    // Walk the existing edges to refuse a cycle: A depends on B depends on A
    // would reload each other forever the first time either file is touched.
    std::vector<mne_asset> stack{ dependent };
    for (size_t i = 0; i < stack.size(); ++i) {
        Asset *cur = resolve(r, stack[i]);
        if (!cur) continue;
        for (mne_asset d : cur->dependents) {
            if (d == dependency) return MNE_ERR_INVALID_ARG;
            stack.push_back(d);
        }
    }
    for (mne_asset d : dep->dependents) if (d == dependent) return MNE_OK;
    dep->dependents.push_back(dependent);
    return MNE_OK;
}

// ------------------------------------------------------------------ poll

static void queue_reload_locked(mne_registry *r, uint32_t slot, uint32_t depth = 0) {
    if (depth > 16) return;                       // paranoia against deep chains
    Asset &a = r->assets[slot];
    if (!a.alive || a.type == UINT32_MAX) return;
    if (a.state == MNE_STATE_PENDING || a.state == MNE_STATE_FINALIZING) {
        a.reload_queued = true;
        return;
    }
    r->stats.reloads++;
    enqueue(r, slot);
    for (mne_asset d : a.dependents) {
        Asset *da = resolve(r, d);
        if (da) queue_reload_locked(r, slot_of(d), depth + 1);
    }
}

uint32_t mne_poll(mne_registry *r) {
    if (!r) return 0;
    uint32_t changed = 0;

    // Single threaded mode: the queue is drained here, so a host that never
    // starts workers still makes progress.
    if (r->cfg.worker_threads <= 1) {
        for (;;) {
            Job job;
            {
                std::lock_guard<std::mutex> lock(r->mutex);
                if (r->queue.empty()) break;
                job = r->queue.front();
                r->queue.pop_front();
            }
            run_job(r, job);
        }
    }

    // Finalise: the second stage runs on THIS thread, which is the whole reason
    // it exists (GPU uploads).
    for (;;) {
        uint32_t slot = UINT32_MAX;
        void *staged = nullptr;
        TypeEntry t;
        {
            std::lock_guard<std::mutex> lock(r->mutex);
            for (uint32_t i = 0; i < r->assets.size(); ++i)
                if (r->assets[i].alive && r->assets[i].state == MNE_STATE_FINALIZING) { slot = i; break; }
            if (slot == UINT32_MAX) break;
            staged = r->assets[slot].staged;
            uint32_t type = r->assets[slot].type;
            if (type < r->types.size()) t = r->types[type];
        }

        mne_result fr = MNE_OK;
        if (t.finalize && staged) fr = t.finalize(staged, t.user);

        void *to_free = nullptr;
        uint32_t free_type = UINT32_MAX;
        {
            std::lock_guard<std::mutex> lock(r->mutex);
            Asset &a = r->assets[slot];
            if (fr == MNE_OK) {
                to_free = a.object;                 // the previous version, on reload
                free_type = a.type;
                if (to_free) r->bytes_resident -= a.bytes;
                a.object = staged;
                a.staged = nullptr;
                a.bytes = 0;
                if (a.type < r->types.size() && r->types[a.type].size_of)
                    a.bytes = r->types[a.type].size_of(a.object, r->types[a.type].user);
                r->bytes_resident += a.bytes;
                a.state = MNE_STATE_READY;
                a.version++;
                a.last_used = ++r->clock;
            } else {
                to_free = staged;
                free_type = a.type;
                a.staged = nullptr;
                a.state = MNE_STATE_FAILED;
                a.error = "finalize failed";
                r->stats.failed++;
            }
            ++changed;
            if (a.reload_queued) {
                a.reload_queued = false;
                queue_reload_locked(r, slot);
            }
        }
        if (to_free) destroy_object(r, free_type, to_free);
    }

    // Hot reload: compare mtimes. Polling rather than inotify keeps this one
    // file and identical on every platform; an editor checking a few hundred
    // files per frame does not register next to the render loop.
    if (r->cfg.watch_files) {
        std::vector<uint32_t> stale;
        {
            std::lock_guard<std::mutex> lock(r->mutex);
            for (uint32_t i = 0; i < r->assets.size(); ++i) {
                Asset &a = r->assets[i];
                if (!a.alive || a.state != MNE_STATE_READY || !a.mtime) continue;
                stale.push_back(i);
            }
        }
        for (uint32_t slot : stale) {
            std::string path;
            uint64_t known = 0;
            {
                std::lock_guard<std::mutex> lock(r->mutex);
                path = r->assets[slot].path;
                known = r->assets[slot].mtime;
            }
            uint64_t now = mtime_of(r, path);
            if (!now || now == known) continue;
            std::lock_guard<std::mutex> lock(r->mutex);
            r->assets[slot].mtime = now;
            queue_reload_locked(r, slot);
            ++changed;
        }
    }

    // Evict down to the budget, least recently used first, never touching
    // anything still referenced or in flight.
    if (r->budget) {
        for (;;) {
            uint32_t victim = UINT32_MAX;
            void *object = nullptr;
            uint32_t type = UINT32_MAX;
            {
                std::lock_guard<std::mutex> lock(r->mutex);
                if (r->bytes_resident <= r->budget) break;
                uint64_t oldest = UINT64_MAX;
                for (uint32_t i = 0; i < r->assets.size(); ++i) {
                    Asset &a = r->assets[i];
                    if (!a.alive || a.state != MNE_STATE_READY || a.refs > 0) continue;
                    if (a.last_used < oldest) { oldest = a.last_used; victim = i; }
                }
                if (victim == UINT32_MAX) break;    // everything is pinned
                Asset &a = r->assets[victim];
                object = a.object;
                type = a.type;
                a.object = nullptr;
                r->bytes_resident -= a.bytes;
                a.bytes = 0;
                a.state = MNE_STATE_UNLOADED;       // stays known, can come back
                r->stats.evictions++;
                ++changed;
            }
            if (object) destroy_object(r, type, object);
        }
    }

    {
        std::lock_guard<std::mutex> lock(r->mutex);
        r->stats.resident = 0;
        r->stats.pending = 0;
        for (const Asset &a : r->assets) {
            if (!a.alive) continue;
            if (a.state == MNE_STATE_READY) r->stats.resident++;
            if (a.state == MNE_STATE_PENDING || a.state == MNE_STATE_FINALIZING) r->stats.pending++;
        }
    }
    return changed;
}

mne_state mne_wait(mne_registry *r, mne_asset h) {
    if (!r) return MNE_STATE_UNLOADED;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(r->mutex);
            Asset *a = resolve(r, h);
            if (!a) return MNE_STATE_UNLOADED;
            if (a->state == MNE_STATE_READY || a->state == MNE_STATE_FAILED ||
                a->state == MNE_STATE_MISSING) return a->state;
            if (a->state == MNE_STATE_PENDING && r->cfg.worker_threads > 1) {
                // Wait for a worker rather than spinning. The predicate re-reads
                // the state because the slot may be recycled underneath us.
                r->done_cv.wait_for(lock, std::chrono::milliseconds(2));
                continue;
            }
        }
        mne_poll(r);            // drives the single threaded case and finalisers
    }
}

mne_state mne_load_blocking(mne_registry *r, const char *path) {
    mne_asset h = mne_load(r, path);
    if (h == MNE_INVALID_ASSET) return MNE_STATE_MISSING;
    return mne_wait(r, h);
}

mne_result mne_reload(mne_registry *r, mne_asset h) {
    if (!r) return MNE_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(r->mutex);
    Asset *a = resolve(r, h);
    if (!a) return MNE_ERR_NOT_FOUND;
    if (a->type == UINT32_MAX) return MNE_ERR_NO_LOADER;
    queue_reload_locked(r, slot_of(h));
    return MNE_OK;
}

uint32_t mne_trim(mne_registry *r) {
    if (!r) return 0;
    uint32_t n = 0;
    for (;;) {
        void *object = nullptr;
        uint32_t type = UINT32_MAX;
        {
            std::lock_guard<std::mutex> lock(r->mutex);
            uint32_t victim = UINT32_MAX;
            for (uint32_t i = 0; i < r->assets.size(); ++i) {
                Asset &a = r->assets[i];
                if (a.alive && a.state == MNE_STATE_READY && a.refs <= 0) { victim = i; break; }
            }
            if (victim == UINT32_MAX) break;
            Asset &a = r->assets[victim];
            object = a.object;
            type = a.type;
            a.object = nullptr;
            r->bytes_resident -= a.bytes;
            a.bytes = 0;
            a.state = MNE_STATE_UNLOADED;
            r->stats.evictions++;
            ++n;
        }
        if (object) destroy_object(r, type, object);
    }
    return n;
}

void mne_get_stats(mne_registry *r, mne_stats *out) {
    if (!r || !out) return;
    std::lock_guard<std::mutex> lock(r->mutex);
    *out = r->stats;
    out->bytes_resident = r->bytes_resident;
    out->bytes_budget = r->budget;
    out->tracked = 0;
    out->resident = 0;
    out->pending = 0;
    for (const Asset &a : r->assets) {
        if (!a.alive) continue;
        out->tracked++;
        if (a.state == MNE_STATE_READY) out->resident++;
        if (a.state == MNE_STATE_PENDING || a.state == MNE_STATE_FINALIZING) out->pending++;
    }
}

const char *mne_last_error(mne_registry *r) { return r ? r->last_error.c_str() : ""; }

} // extern "C"
