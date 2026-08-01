/*
 * Mnemosyne - an engine-agnostic asset runtime.
 *
 * Layer model:
 *   your filesystem / pack files  -> bytes            (Mnemosyne finds them)
 *   Mnemosyne                     -> identity, cache, lifetime, hot reload
 *   your loaders                  -> bytes become a mesh, a texture, a sound
 *   your engine                   -> asks for "models/crate.glb" and forgets
 *
 * The library deliberately knows nothing about what an asset *is*. It never
 * parses a mesh or decodes a PNG. You register a loader per type; it handles
 * everything around that: where the bytes come from, loading them off the main
 * thread, not loading the same file twice, throwing things out when memory runs
 * short, and noticing when a file changed on disk so the game can pick it up
 * without a restart.
 *
 * That split is the whole point. An asset system that knows about meshes ends
 * up owning the renderer, and then it cannot be reused.
 *
 * Two kinds of identity, and the difference matters
 *   mne_id      A 64 bit hash of the normalised path. The SAME on every
 *               machine, every run, every platform - so it can be written into
 *               a save file, sent over the network, or used as a key in a
 *               deterministic simulation.
 *   mne_asset   A local handle: slot plus generation. Cheap, but only valid in
 *               this process, in this run. Never serialise one.
 *
 * Threading contract
 *   - mne_load, mne_release, mne_state_of, mne_get and the query functions are
 *     safe from any thread.
 *   - mne_poll() must be called from the thread that owns your GPU context (in
 *     practice the main thread). Finalisers - the part of a load that has to
 *     touch the GPU - run there and nowhere else.
 *   - Loaders themselves run on worker threads and must not touch your engine.
 *
 * License: MIT. See LICENSE.
 */
#ifndef MNEMOSYNE_H
#define MNEMOSYNE_H

#include <stdint.h>
#include <stddef.h>

#if defined(_WIN32) && defined(MNEMOSYNE_BUILD_SHARED)
#  define MNE_API __declspec(dllexport)
#elif defined(_WIN32) && defined(MNEMOSYNE_USE_SHARED)
#  define MNE_API __declspec(dllimport)
#else
#  define MNE_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mne_registry mne_registry;

/* Stable across machines and runs. Safe to serialise. */
typedef uint64_t mne_id;
#define MNE_INVALID_ID ((mne_id)0)

/* Local handle: (slot + 1) | (generation << 24). A stale handle is inert, never
 * a crash. Do NOT serialise this - use mne_id_of(). */
typedef uint32_t mne_asset;
#define MNE_INVALID_ASSET ((mne_asset)0)

typedef enum mne_result {
    MNE_OK                = 0,
    MNE_ERR_INVALID_ARG   = -1,
    MNE_ERR_OUT_OF_MEMORY = -2,
    MNE_ERR_NOT_FOUND     = -3,
    MNE_ERR_IO            = -4,
    MNE_ERR_FORMAT        = -5,
    MNE_ERR_NO_LOADER     = -6,
    MNE_ERR_STATE         = -7,
    MNE_ERR_FULL          = -8
} mne_result;

typedef enum mne_state {
    MNE_STATE_UNLOADED = 0,  /* known, not resident                              */
    MNE_STATE_PENDING,       /* a worker is reading or decoding it               */
    MNE_STATE_FINALIZING,    /* decoded, waiting for mne_poll on the main thread */
    MNE_STATE_READY,         /* mne_get() returns the object                     */
    MNE_STATE_FAILED,        /* the loader refused it - see mne_error_of()       */
    MNE_STATE_MISSING        /* no such file in any mounted source               */
} mne_state;

/* ---- loaders ----------------------------------------------------------- */

/*
 * Turns bytes into your object. Runs on a WORKER THREAD: it must not touch the
 * GPU, the renderer, or any engine global. Return MNE_OK and set *out_object,
 * or return an error and leave it alone.
 *
 * `bytes` is owned by the registry and is valid only for the duration of the
 * call. Copy what you need.
 */
typedef mne_result (*mne_load_fn)(const char *path, const void *bytes, size_t size,
                                  void **out_object, void *user);

/*
 * Optional second stage, run from mne_poll() on the calling thread. This is
 * where a GPU upload belongs: the decode happened off-thread, the upload
 * happens where the context lives. Without this every texture loader would have
 * to be written twice, or forced onto the main thread entirely.
 */
typedef mne_result (*mne_finalize_fn)(void *object, void *user);

/* Called when the asset is evicted or the registry shuts down. Runs on the
 * thread that triggered it - usually the main thread via mne_poll. */
typedef void (*mne_free_fn)(void *object, void *user);

/* How much memory this object costs, for the budget. Returning 0 means "do not
 * count it", which makes the budget meaningless - implement it. */
typedef size_t (*mne_size_fn)(const void *object, void *user);

typedef struct mne_type_desc {
    const char     *name;        /* "mesh", "texture", ... for diagnostics     */
    const char     *extensions;  /* comma separated, no dots: "png,jpg,tga"    */
    mne_load_fn     load;        /* required                                   */
    mne_finalize_fn finalize;    /* optional                                   */
    mne_free_fn     free_object; /* required                                   */
    mne_size_fn     size_of;     /* optional but strongly recommended          */
    void           *user;
} mne_type_desc;

/* ---- registry ---------------------------------------------------------- */

typedef struct mne_config {
    uint32_t max_assets;      /* 0 -> 8192                                     */
    uint32_t worker_threads;  /* 0 -> hardware_concurrency-1, 1 -> synchronous */
    uint64_t memory_budget;   /* bytes, 0 -> unlimited (nothing is evicted)    */
    int      watch_files;     /* 1 -> mne_poll checks mtimes and hot reloads   */
} mne_config;

MNE_API mne_registry *mne_create(const mne_config *cfg);
MNE_API void          mne_destroy(mne_registry *r);

/* Register before loading anything of that type. Re-registering a name replaces
 * it, which is how a host swaps a stub loader for the real one. */
MNE_API mne_result mne_register_type(mne_registry *r, const mne_type_desc *desc);

/* ---- where bytes come from --------------------------------------------- */

/*
 * Sources are searched in order of priority, HIGHEST first. That is what makes
 * mods and patches work: mount the shipped pack at 0 and a mod folder at 10,
 * and the mod's copy of "textures/hero.png" wins without anything else
 * changing.
 */
MNE_API mne_result mne_mount_dir(mne_registry *r, const char *dir, int priority);
MNE_API mne_result mne_mount_pack(mne_registry *r, const char *pack_path, int priority);
MNE_API void       mne_unmount_all(mne_registry *r);
/* Which source a path resolves to, for diagnostics. Empty when not found. */
MNE_API const char *mne_resolve(mne_registry *r, const char *path, char *out, size_t out_size);
MNE_API int         mne_exists(mne_registry *r, const char *path);

/* Reads a file through the mount table without involving the cache - config
 * files, shader sources, anything you want as plain bytes. Returns the size
 * needed; pass buf = NULL to ask first. */
MNE_API size_t mne_read_file(mne_registry *r, const char *path, void *buf, size_t buf_size);

/* ---- identity ---------------------------------------------------------- */

/* Hash of the normalised path: backslashes become slashes, "./" and "a/../"
 * collapse, case is preserved (Linux is case sensitive and pretending otherwise
 * breaks at the worst possible moment). Pure function - no registry needed. */
MNE_API mne_id     mne_id_from_path(const char *path);
MNE_API mne_result mne_normalize_path(const char *path, char *out, size_t out_size);

/* ---- loading ----------------------------------------------------------- */

/* Starts a load and returns immediately. Loading the same path twice returns
 * the same handle with the reference count raised - the file is read once. */
MNE_API mne_asset mne_load(mne_registry *r, const char *path);
/* Forces a type instead of guessing from the extension. */
MNE_API mne_asset mne_load_as(mne_registry *r, const char *path, const char *type_name);
/* Blocks until the asset is READY or FAILED. Runs finalisers itself, so it is
 * only safe on the main thread. */
MNE_API mne_state mne_load_blocking(mne_registry *r, const char *path);

MNE_API void      mne_retain(mne_registry *r, mne_asset a);
MNE_API void      mne_release(mne_registry *r, mne_asset a);
MNE_API mne_state mne_state_of(mne_registry *r, mne_asset a);
/* The loaded object, or NULL unless the state is READY. */
MNE_API void     *mne_get(mne_registry *r, mne_asset a);
/* Blocks until this one asset settles. Main thread only, same reason. */
MNE_API mne_state mne_wait(mne_registry *r, mne_asset a);

MNE_API mne_id      mne_id_of(mne_registry *r, mne_asset a);
MNE_API mne_asset   mne_find(mne_registry *r, mne_id id);
MNE_API const char *mne_path_of(mne_registry *r, mne_asset a);
MNE_API const char *mne_error_of(mne_registry *r, mne_asset a);
/* Increments every time the asset is (re)loaded. A host that caches anything
 * derived from an asset compares this and rebuilds when it moves. */
MNE_API uint32_t mne_version_of(mne_registry *r, mne_asset a);

/*
 * `dependent` is reloaded whenever `dependency` is. A material that references
 * three textures declares them here, and editing a texture on disk refreshes
 * the material too. Cycles are rejected.
 */
MNE_API mne_result mne_add_dependency(mne_registry *r, mne_asset dependent, mne_asset dependency);

/* ---- per frame --------------------------------------------------------- */

/*
 * Runs finalisers, applies hot reloads, and evicts down to the budget. Call it
 * once per frame from the thread that owns the GPU context. Returns the number
 * of assets that changed state, so a host can tell "something happened" without
 * polling every handle.
 */
MNE_API uint32_t mne_poll(mne_registry *r);

/* Forces a reload of one asset (and everything that depends on it), whether or
 * not the file changed. */
MNE_API mne_result mne_reload(mne_registry *r, mne_asset a);
/* Drops everything not currently referenced, ignoring the budget. */
MNE_API uint32_t mne_trim(mne_registry *r);

MNE_API void mne_set_budget(mne_registry *r, uint64_t bytes);

typedef struct mne_stats {
    uint32_t tracked;        /* assets the registry knows about        */
    uint32_t resident;       /* currently in memory (READY)            */
    uint32_t pending;        /* being loaded right now                 */
    uint32_t failed;
    uint64_t bytes_resident;
    uint64_t bytes_budget;
    uint64_t loads;          /* cumulative: how many loads ran         */
    uint64_t cache_hits;     /* loads served from the cache instead    */
    uint64_t evictions;
    uint64_t reloads;
} mne_stats;

MNE_API void        mne_get_stats(mne_registry *r, mne_stats *out);
/* Last error message from the registry itself (not from a specific asset). */
MNE_API const char *mne_last_error(mne_registry *r);

/* ---- pack files -------------------------------------------------------- */

/*
 * One file instead of ten thousand: shipping a folder tree means ten thousand
 * open() calls at startup and an install that antivirus loves to scan. A pack
 * is a flat archive with a sorted index, stored uncompressed so the runtime
 * needs no decompressor and can read straight out of it.
 */
MNE_API mne_result mne_pack_write(const char *out_path, const char *root_dir,
                                  char *err, size_t err_size);
/* Lists what is inside, without mounting it. Returns the entry count; pass
 * out = NULL to ask first. Strings stay valid until the next call. */
MNE_API uint32_t mne_pack_list(const char *pack_path, const char **out, uint32_t max);

#ifdef __cplusplus
}
#endif

#endif /* MNEMOSYNE_H */
