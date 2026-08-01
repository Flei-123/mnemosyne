# Mnemosyne

An engine-agnostic asset runtime in C++17. No dependencies beyond a compiler and
pthreads.

```
your filesystem / pack files  ->  bytes            (Mnemosyne finds them)
Mnemosyne                     ->  identity, cache, lifetime, hot reload
your loaders                  ->  bytes become a mesh, a texture, a sound
your engine                   ->  asks for "models/crate.glb" and forgets
```

The library never parses a mesh or decodes a PNG. You register a loader per
type; it handles everything around that. That split is the whole point - an
asset system that knows what a mesh is ends up owning the renderer, and then it
cannot be reused.

## Why bother

A `std::unordered_map<std::string, Mesh*>` gets you through the first demo. What
it does not get you:

- **The same file loaded twice** because one call said `models/crate.glb` and
  another said `models/./crate.glb`.
- **A hitch every time a level streams**, because decoding happens on the thread
  that is also drawing.
- **A restart for every texture tweak**, because nothing notices the file
  changed.
- **Running out of memory**, because nothing is ever thrown away.
- **A mod that cannot override anything**, because paths go straight to `fopen`.
- **A ten thousand file install**, because there is no archive format.

Those are the six problems this solves, and they are all boring infrastructure
that every project rewrites badly.

## Two kinds of identity

| | what it is | lifetime | serialise it? |
|---|---|---|---|
| `mne_id` | 64 bit hash of the normalised path | forever, every machine | **yes** |
| `mne_asset` | slot + generation handle | this run, this process | **never** |

`mne_id` is what goes in a scene file or over the network - it is identical on
every platform and every run, which is what a deterministic simulation needs.
`mne_asset` is the cheap local handle you actually call functions with. A stale
one is inert, never a crash.

Path normalisation is deliberately strict: backslashes become slashes, `./` and
`a/../` collapse, leading slashes and drive letters are stripped, and **case is
preserved** - Linux is case sensitive and pretending otherwise breaks at the
worst possible moment.

## Threading

- `mne_load`, `mne_release`, `mne_get`, `mne_state_of` and the query functions
  are safe from any thread.
- Loaders run on worker threads. They must not touch the GPU or your engine.
- `mne_poll()` runs on the thread that owns your GPU context - once per frame.

The two stage loader is why that works: `load` decodes off-thread, `finalize`
uploads on the main thread. Without it every texture loader would have to be
written twice, or forced onto the main thread entirely.

```c
mne_type_desc t = {0};
t.name = "texture";
t.extensions = "png,jpg,tga";
t.load     = decode_png;      /* worker thread, CPU only        */
t.finalize = upload_to_gpu;   /* main thread, from mne_poll     */
t.free_object = destroy_texture;
t.size_of  = texture_bytes;   /* implement this or the budget is a lie */
mne_register_type(reg, &t);
```

`worker_threads = 1` means no threads at all - the work happens inside
`mne_poll`. Tests and single threaded hosts stay deterministic.

## Mounts, mods and packs

Sources are searched by priority, highest first:

```c
mne_mount_pack(reg, "game.mnp", 0);   /* shipped content */
mne_mount_dir (reg, "mods/hd", 10);   /* wins            */
```

The mod's copy of `textures/hero.png` now wins, and nothing else in the game
changes. Patching is the same mechanism.

A pack is a flat archive with an index sorted by id, **stored uncompressed** on
purpose: the runtime needs no decompressor, reads go straight to an offset, and
the installer's own compression handles download size anyway. Building the same
tree twice produces byte identical packs, so a patch does not ship the whole
archive again.

```
./build/mnepack build game.mnp assets/
./build/mnepack list  game.mnp
```

## Lifetime

`mne_release` does **not** free. An asset released this frame and asked for again
next frame is the most common pattern in a level stream; freeing eagerly would
reload it every time. Eviction is the budget's job, least recently used first,
and a referenced asset is never evicted.

An evicted asset stays *known* - it keeps its handle and loads again on demand.

## Hot reload

With `watch_files = 1`, `mne_poll` compares mtimes and reloads what changed. The
handle stays the same and `mne_version_of` increments, so a host that caches
anything derived from an asset just compares the version and rebuilds.

`mne_add_dependency(material, texture)` propagates it: editing the texture
refreshes the material too. Cycles are rejected rather than looping forever.

Polling rather than inotify keeps this one file and identical on every platform.
A few hundred stat calls per frame does not register next to a render loop.

## Build

```
./build.sh
./build/test_mnemosyne
./build/hello_assets . README.md
```

75 assertions, clean under ThreadSanitizer and AddressSanitizer.

## Bugs this cost to find

- **The very first load deadlocked.** Stamping a freshly loaded asset with its
  mtime called a helper that took the registry lock - which was already held.
  `std::mutex` is not recursive, so there are now two variants and the locked
  one is named for it.
- **A load that finishes after its asset was released** would attach the object
  to whatever reused the slot. The worker re-checks the generation and throws
  the orphaned result away.

## Not there yet

- No compression inside packs. Deliberate for now (see above), but a per entry
  codec is the obvious next step.
- No streaming of partial assets - a file is loaded whole or not at all, so very
  large textures cannot be mip-streamed.
- `mne_pack_list` returns pointers into a static buffer, so it is not thread
  safe. It is a tool function; the runtime path does not use it.
- Directory watching is per file stat, not a filesystem event API. Fine for
  hundreds of assets, not for a hundred thousand.

MIT. See LICENSE.
