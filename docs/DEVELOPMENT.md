# Developing ArcXe: the maintainer's guide

> [!NOTE]
> **Who this is for:** maintainers, and anyone who builds ArcXe from source, changes it or runs it on a card by
> hand. Commands are given from the repository's root. What was measured at each step of the work is in
> [RECORD.md](RECORD.md); the design, and what was read in macOS, is in [HOW-IT-WORKS.md](HOW-IT-WORKS.md); to
> install a release and use it, read the [README](../README.md).

| Section | What is in it |
|---|---|
| [How it is put together](#how-it-is-put-together) | the file map: what each directory and file of the repository is |
| [Build and test](#build-and-test) | the host tests and the kexts; [Mesa's Vulkan driver](#mesas-vulkan-driver), [the Metal driver](#the-metal-driver), [a browser](#a-browser), [WebKit](#webkit) and [the conformance tests](#the-conformance-tests) on a card |
| [Install (on the machine with the card)](#install-on-the-machine-with-the-card) | OpenCore settings, and installing a build from a checkout |
| [Running it](#running-it) | every key of `/Library/ArcXe/config` and the boot arguments; [from a process](#from-a-process-levels-6-to-9); [the trace and the boot guard](#the-trace-and-the-boot-guard); [if the machine hangs at boot](#if-the-machine-hangs-at-boot) |
| [What is left](#what-is-left) | the work that remains, in the order it depends on itself |
| [Licence and credits](#licence-and-credits) | what is under which licence |

## How it is put together

The diagram of the pieces as they are now is in the [README](../README.md#how-it-is-put-together); the one drawn
before the desktop is in [RECORD.md](RECORD.md#how-it-was-put-together-before-the-desktop).

| Path | What |
|---|---|
| `kexts/ArcXe/core/` | The bring-up, ported from Linux `xe` (v6.12, MIT) to plain C. One file per `xe` file it follows. |
| `kexts/ArcXe/os/xe_os.h` | Everything the core asks of the machine: registers, PCI, time, DMA memory, kernel memory for its bookkeeping, windows onto video memory, firmware files, checkpoints, (level 6) reading and writing a process's memory and mapping a buffer into it, (level 7) the card's interrupt: a handler, and a wait that sleeps until it has run, (level 8) a timer, and (level 9) pinning a process's own pages for the card. |
| `kexts/ArcXe/arcxe_uapi.h` | What a process says to the driver: Linux's `xe_drm.h` and `drm.h`, and the three calls that are ArcXe's own. |
| `kexts/ArcXe/os-xnu.cpp`, `ArcXe.cpp` | That interface on XNU, and the IOKit driver around it. |
| `kexts/ArcXe/arcxe_guard.h` | The trace file format, the boot guard and the config file, as plain C. |
| `kexts/ArcXe/arcxe_iomap.h` | The options a view of a buffer in a process is made with, as plain C, for the kext and for the model (0.8.1). |
| `kexts/ArcXe/compat/` | The few Linux type and bit helpers the vendored headers need. |
| `vendor/linux/` | Intel's register, command and GuC interface headers from Linux v6.12, and the headers of the interface to user space (`xe_drm.h`, `drm.h`, `drm_mode.h`), byte for byte (`build/sync_linux_headers.sh`). |
| `kexts/ArcXeFB/` | The framebuffer kext, and its checks as plain C (`arcxefb_geom.h`). |
| `tests/host/` | A register-level model of a DG2 card and the tests that run the core on it. |
| `anv/` | Mesa for ArcXe: the commit it is built from (`MESA_BASE`), the patch to Mesa's own files (`anv-macos.patch`), and `arcxe/`: the connection to the kext and the libdrm functions ANV uses, which the build copies into Mesa's tree. |
| `build/anv_toolchain.sh`, `build/build_anv.sh` | The tools the Mesa build needs, in one directory, and the build of `libvulkan_intel.dylib` from a Mesa clone. |
| `tools/arcxe-vk.c`, `tools/arcxe-vk-shaders/` | A Vulkan program without a loader: device, triangle, compute shader, and what the port changed in Mesa. |
| `tools/arcxe-layer-test.c` | The layer of `anv/arcxe/` by itself on the card, without Mesa. |
| `build/build_deqp.sh` | Khronos's Vulkan conformance tests: fetch them and what they build with, cross-compile `deqp-vk` for x86_64, pack what the machine with the card needs. |
| `tools/arcxe-vk-icd-shim.c` | The one symbol a program written for a Vulkan loader wants (`vkGetInstanceProcAddr`), on top of the driver: how `deqp-vk` loads it without a loader. |
| `tests/cts/` | The subset of the conformance tests that is run (`subset.txt`), the runner that gives each chunk of cases a process and a watchdog (`run_cts.py`), the run of all groups with a bring-up before and a check of the driver after each (`run_subset.sh`), and the tables (`summarize.py`, `mesa_lists.py`). |
| `kexts/ArcXe/arcxe_metal.h` | When the service Metal looks for exists, and what it is, as plain C for the kext and for the model (0.9.0). |
| `metal/` | The Metal driver bundle: `ArcXeMTLDriver.m`, the bundle's own binary, and `arcxe_mtl_gate.h`, which process gets a device (plain C, run by the host tests); `driver/`: the driver, Metal's objects (`AXMDevice.m`, `AXMResources.m`, `AXMLibrary.m`, `AXMCommands.m`, and `AXMArgument.m` for argument buffers) on Vulkan (`axm_vk.c`), the way from a Metal library to SPIR-V (`axm_translate.m`), and five headers of plain C that the host tests run: pixel and vertex formats (`axm_formats.h`), what a SPIR-V module declares and the driver's changes to one (`axm_spirv.h`), the tables between Metal's arguments and Vulkan's (`axm_bind.h`), which ranges of a heap are taken (`axm_heap.h`), the numbers of textures and samplers and the layout of an argument buffer (`axm_argbuf.h`). MIT, this project's. (Corrected 2026-12-04: `driver/` also has `AXMIndirect.m` (indirect command buffers, as far as the processor fills them), `axm_store.m` (the store of translated shaders on disk) and `axm_pipe.c` (the driver's marks for the kext's display pipe), and `shaders/` the driver's own three shaders (the words of an indirect dispatch, and a stencil resolve by the sample the depth resolve chose), which `shaders.sh` compiles into `axm_shaders_spv.h`; the host tests run nine of its plain-C headers, the five above and `axm_mtlb.h` (the container of a Metal library), `axm_surface.h` (a texture on an IOSurface whose own pages are given to the card), `axm_events.h` (events in a command buffer) and `axm_store.h` (when an entry of that store is believed), and `metal/arcxe_mtl_gate_file.h`, which reads the list of processes from its file.) |
| `metal/driver/axm_tess.h`, `axm_mesh.h`, `AXMAccel.m`, `AXMFunctions.m`, `AXMArchive.m` | What GPU family Metal3 brought (2026-12-05; [HOW-IT-WORKS.md](HOW-IT-WORKS.md#metal-3)): the two stages before a tessellation evaluation stage, and a small writer of SPIR-V modules for them (plain C); a mesh or object function's kernel made a mesh or task stage (plain C); acceleration structures and their encoder; function handles and visible function tables; binary archives. |
| `tools/metal/amt_metal3.m` | The part `metal3` of the test program: tessellation, mesh shaders, ray tracing, function tables, binary archives, fast resource loading, a fragment's primitive ID and LOD queries. |
| `tests/host/test_metal7.h`, `tests/host/spirv_probe4.h` | Host tests of `axm_tess.h`, `axm_mesh.h` and of acceleration structures in the binding table, on six modules the translator made. |
| `translator/` | The shader translator: metal2vulkan with NullMoth's changes and C interface, copied from the reference, with this project's changes to it (eight defects fixed, each with a test of its own; `NOTICE` lists them). **LGPL-3.0-or-later** (`translator/LICENSE`); built as a library of its own. |
| `build/build_translator.sh`, `build/build_metal.sh`, `build/build_metal_tests.sh` | The translator's library (fetching Rust's standard library for x86_64 and the lock file's crates into one directory); the bundle, and `arcxe-xlate`; the Metal test program, for the machine with the card and for the Mac it is built on. |
| `package/install_metal.sh` | Puts the bundle into `/Library/GPUBundles` and names the processes that may use it; `--webkit` puts it where WebKit's GPU process may load it, with a link in `/Library/GPUBundles`; `--remove` takes it all away. |
| `tools/arcxe-metal.m`, `tools/metal/` | A Metal program that uses the public interface only: devices, resources, a clear, a triangle, and in `tools/metal/` the parts for the rest of Metal (`amt_bind.m`, `amt_texture.m`, `amt_raster.m`, `amt_compute.m`, `amt_blit.m`, `amt_gaps.m`, `amt_every.m`, `amt_caps.m`, `amt_lost.m`, and `amt_frameworks.m`, which hands the device to Apple's frameworks; `amt.h` and `amt_more.h` are what they share). Each check computes what Metal must give; `--ref` runs the same on a Mac's own device. (Corrected 2026-12-04: `tools/metal/` has eighteen parts, the table of parts in `arcxe-metal.m`, besides the program's own devices, resources, clear and triangle; also `amt_argbuf.m` (argument buffers), `amt_broad.m` (Apple's frameworks asked for what they have), `amt_layer.m` (a `CAMetalLayer` without a window), `amt_compositor.m` (Core Animation's renderer, the compositor's part), `amt_server.m` with `amt_skylight.m` (what WindowServer's compositor asks beyond that renderer) and `amt_pipe.m` (the kext's display pipe), and `family` and `apps` below; `amt_window.m` is `--window`, the only thing the program shows on a screen; `amt_common.m` holds the shared helpers `amt.h` declares; `amt_metallib.h` is the library Apple's compiler made of `amt_metallib.metal`, written by `amt_metallib.sh` and `gen/amt_metallib_gen.m`.) |
| `tools/arcxe-xlate.m` | The driver's way from Metal source to SPIR-V on any Mac, without the card: writes each function's LLVM assembly, SPIR-V and reflection. |
| `tests/browser/` | A browser on the card, driven from another Mac through its debugging interface: `chrome.sh` starts Chrome on the machine with the card over SSH, `cdp.mjs` reads what `chrome://gpu` shows and runs the tests beside it (`webgl.js`, `webgpu.js`, `canvas2d.js`, `video.js`, `control-flow.js`: a loop left by `continue`, `break` and `return`, which Mesa's SPIR-V front end got wrong), `conformance.mjs` runs Khronos's WebGL conformance tests from their own runner page, all of a version or the part an expression names. |
| `tools/metal/amt_family.m` | The part `family` of the test program: what the GPU families above Common1 add (several viewports, layered passes, stencil feedback, raster order groups, indirect command buffers), the LOD clamps of a sampler's binding, and integers read as floats. |
| `tools/metal/amt_apps.m` | The part `apps` of the test program: what programs nobody here wrote asked once every program was given a device (a fragment function that walks a buffer with a pointer, by elements and by bytes; a function with a visible function linked into it; an sRGB texture named for all three usages; a fence; and what a game's Vulkan asked through MoltenVK: texture buffers, a fragment function that takes a part of what the vertex function hands on, a magnified texture sampled with the function's own derivatives). |
| `tests/metal/run_metal.sh`, `tests/metal/run_parts.sh` | That program run repeatedly, by several processes, with processes that exit in the middle (the first: the triangle; the second: the parts, the frameworks, the kernel that never ends alone and beside a process that draws, and all of it once more with a bundle that has Mesa's assertions on), and the driver's memory and the desktop looked at before and after. |
| `tests/metal/run_broad.sh`, `tests/metal/compare_broad.py` | Apple's frameworks asked for what they have, on the card (every built-in Core Image filter, 123 kernels of Metal Performance Shaders, 70 scenes of SceneKit, 42 of SpriteKit), and the card's results against Apple's device's, per framework. |
| `tests/metal/compare.py` | Compares what the program read back on two machines (`--record`), value for value. |
| `tests/host/test_metal2.h`, `tests/host/test_metal3.h`, `tests/host/spirv_probe.h`, `tests/host/spirv_probe2.h` | Host tests of the driver's four plain-C headers, on SPIR-V modules the translator made. (Corrected 2026-12-04: the host tests of the Metal driver are `tests/host/test_metal.h` to `test_metal6.h`, which also read `spirv_probe3.h` and `metallib_probe.h`; they run the nine headers named under `metal/` above and `metal/arcxe_mtl_gate.h` and `arcxe_mtl_gate_file.h`.) |
| `tools/arcxe-bench.m` | How fast the card does a few plain things through Metal's public interface (10,000 draws in a pass, full-screen layers, a mesh, a kernel, tiny command buffers, uploads, a readback, buffers and textures made and released, a small frame), each timed with the processor time it took in the process and in the kernel; it checks nothing. Built by `build/build_metal_tests.sh` as `arcxe-bench` (for the machine with the card) and `arcxe-bench-ref` (`--ref`: this Mac's own device). What it showed: [HOW-IT-WORKS.md](HOW-IT-WORKS.md#10-what-a-draw-and-a-call-cost-0260), section 10. |
| `kexts/ArcXe/core/xe_media.c` | The video engines (0.27.0, config `media=1`): the four stages after level 8's that set up the decoders and enhancers, run a batch on each, record the two classes' default context images and have a client inside the driver run jobs on them; and taking them away again when a stage fails. |
| `kexts/ArcXe/core/xe_heci.c`, `xe_huc.c` | The HuC firmware (0.28.0): a client of the card's GSC over its HECI interface (reset, the bus conversation, the firmware's clients, a command whose request and answer lie in video memory), and what is asked of the GSC with it: its memory, the image, the request to load and verify it. The interface was read from Linux's `mei` driver, which is GPL-2.0; the code is this project's own (`NOTICE`). |
| `package/huc_fetch.sh` | Fetches `i915/dg2_huc_gsc.bin` from linux-firmware and checks that it is a HuC image of the kind these cards' GSC is handed; `install.sh --video` runs it. |
| `tests/host/test_huc.h` | The HuC on the model, which has a GSC behind HECI: the load, a GSC whose PXP client wants a connection, a second bring-up, a sleep, every way the GSC can refuse, and memory the GSC was told of by somebody else. |
| `tests/host/test_media.h` | Those stages on the model, whose card has the engines of an A750: what they leave on the card, a process on the engines, a job that never ends on a decoder, the controls, a card without video engines, a sleep. |
| `tests/video/` | The video engines from a process, on the machine with the card: `make_clips.sh` makes the clips with an ffmpeg's software encoders, `decode.sh` decodes them on the card through an ffmpeg built with Vulkan and compares every frame with a software decode, `encode.sh` encodes on the card and measures the result against its source. |
| `tools/arcxe-soak.sh` | A line a minute about a WindowServer that composites on the card (its process, the console's user, the pipe's counts), read-only, until it is gone or the hours are over. |
| `tools/arcxe-bringup.sh`, `tools/arcxe-regid.m`, `tools/arcxe-kernel.m`, `tools/vm-restart.sh` | One bring-up by hand, waited for, with how it ended; what CoreDisplay asks Metal for a display's accelerator (`MTLCopyDeviceForRegistryID`), asked in any process, and with `--inherited` the creation methods Metal's base class answers in the driver's place; compute pipelines for every kernel of a compiled library, built the ways Core Animation builds its own; and the test VM's restart from the development Mac ([docs/TEST-VM.md](TEST-VM.md)). |
| `licenses/` | Mesa's licence text; the translator's (LGPL-3.0 and the GPL-3.0 it refers to) and the list of the Rust crates it is built with. |
| `package/`, `tools/` | Install, uninstall, firmware fetch, the report tool, `arcxe-client.c`: a process that opens the driver and runs jobs on the card, and `arcxe-anv.h`: the calls Mesa's Vulkan driver makes, in its order, used by that program and by the host tests. |

More in [docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md).

## Build and test

The Command Line Tools are enough; Xcode is not needed. Building works on Apple silicon too (the output is x86_64).

```bash
tests/run.sh
```

```bash
build/build_kexts.sh
```

The first runs the core on the simulated card (99,564 checks; 99,800 when a real `dg2_guc_70.bin` is given as an
argument or is at `tests/host/fw/`). The second writes `out/kexts/ArcXe.kext` and `out/kexts/ArcXeFB.kext`, and next
to each a list of the kernel symbols it imports. (With the video engines' and the HuC's tests, 2026-12-05: 108,738 checks.)
(Corrected 2026-12-04: at commit `6dbec70` the first makes 104,282
checks, none failed, from the repository alone; a checkout that also has the card's VBT reading at
`out/readings/modeset-2026-11-29/a750-vbt.bin`, which is not in the repository, makes 104,286, and with the firmware
file six more tests run on Intel's image, whose checks were not counted.)

### Mesa's Vulkan driver

```bash
build/anv_toolchain.sh out/mesa-toolchain fetch
```

```bash
build/anv_toolchain.sh out/mesa-toolchain build
```

```bash
git clone --depth 1 --branch mesa-26.3.0-rc3 https://gitlab.freedesktop.org/mesa/mesa.git out/mesa-src/mesa
```

```bash
build/build_anv.sh out/mesa-src/mesa out/mesa-toolchain out/anv-release
```

The first downloads the build tools (about 1.6 GB, most of it LLVM's own macOS binary, which exists for Apple
silicon only; nothing is installed outside that directory), the second unpacks and builds them (about 9 GB), the
third fetches Mesa (about 560 MB), the fourth writes `out/anv-release/libvulkan_intel.dylib` for x86_64 in about
five minutes. `ANV_DEBUG_BUILD=1` gives a build with assertions. Why each tool is needed and what the patch
changes is in [docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 6.

```bash
clang -arch x86_64 -O2 -Wall -Iout/mesa-src/mesa/include tools/arcxe-vk.c -o out/anv/arcxe-vk
```

Copy `arcxe-vk` and `libvulkan_intel.dylib` into one directory on the machine with the card, bring the driver up
to level 6 or higher, and run it as root:

```bash
sudo out/anv/arcxe-vk -v
```

It finds the card, creates a device, draws a triangle and checks every pixel (`--ppm <file>` writes the
picture), runs a compute shader and checks every value, and tries what the port changed in Mesa: timeouts,
timestamps, mappings, a host pointer. `--frames <n>` and `--loop <n>` repeat it, `--die-mid` exits in the middle,
and `--hang` first hands the card a compute shader that never ends and reports how Mesa takes the lost device.

### The Metal driver

```bash
build/build_translator.sh out/rust out/translator fetch
```

```bash
TRANSLATOR=out/translator/libnvmtl_translate.dylib build/build_metal.sh out/anv-release/libvulkan_intel.dylib
```

```bash
build/build_metal_tests.sh
```

The first builds the shader translator with the Rust compiler that is on the Mac (rustup's; nothing is written
into its directories). With `fetch` it downloads Rust's standard library for x86_64 (28 MB, checked against the
release's manifest) and the 17 crates the translator's lock file names into `out/rust`; without it nothing is
downloaded. The second writes `out/metal/ArcXeMTLDriver.bundle` (46 MB, most of it Mesa), signed ad hoc, and
`out/metal/arcxe-xlate`; given `out/anv-debug/libvulkan_intel.dylib` and another directory (`out/metal-debug`) it
makes a second bundle with Mesa's assertions on, which is never installed: `tests/metal/run_parts.sh` takes it as
its last argument and loads it directly. The third builds the test program twice: `out/metal/arcxe-metal` for the machine with
the card and `out/metal/arcxe-metal-ref` for this Mac, where

```bash
out/metal/arcxe-metal-ref --ref --all --record out/metal/ref.rec
```

runs every part on the Mac's own Metal device and records what it read back (`--only <part>` and `--sub <text>`
choose; `--only family` is what the GPU families above Common1 add, and part of `--all`; `--only apps` is what
programs nobody here wrote asked once every program had a device (176 checks), and part of `--all` too;
`--only frameworks` and `--only broad` hand the device to Apple's frameworks and `--only layer` puts a
`CAMetalLayer` on it without a window: the three are not part of `--all`; the part `lost` is
never run this way: a kernel that never ends would hang that Mac's GPU). On the
machine with the card, with the bundle and the program copied there:

```bash
sudo package/install_metal.sh --allow arcxe-metal
```

```bash
printf 'level=8\nauto=0\nclient-any-user=1\nmetal=1\n' | sudo tee /Library/ArcXe/config
```

```bash
sudo sysctl debug.arcxe_run=1
```

```bash
sudo sysctl debug.arcxe_metal=60
```

```bash
out/metal/arcxe-metal -v
```

The first puts the bundle into `/Library/GPUBundles` and the program's name into `/Library/ArcXe/metal-allow`
(`--remove` takes both away again). The next two bring the driver up with the service allowed, the fourth
publishes the service for 60 seconds, and the last runs the program as an ordinary user. A process needs the
service only at the moment it first asks Metal for a device; a device it has got goes on working when the service
is gone. `out/metal/arcxe-metal --all --unannounced -v` runs every part. `tests/metal/run_metal.sh
out/metal/arcxe-metal <arcxe-client> <arcxe-vk>` does the bring-up and runs the first parts in every way of the
status table of [RECORD.md](RECORD.md#status); `tests/metal/run_parts.sh out/metal/arcxe-metal <arcxe-client> <arcxe-vk> [record file] [seconds]
[debug bundle]` does the same for the others, for the frameworks and for the layer, and writes three records
(`<record file>`, `<record file>.frameworks` and `<record file>.layer`), and

```bash
tests/metal/compare.py out/metal/ref.rec out/metal/card.rec
```

compares the card's record with the Mac's (`--known <text>` would name the results of a limit that is written
down, to be listed without failing the comparison; there is none at present). Apple's frameworks asked for what
they have are a part of their own, `broad`, with a script and a comparison of their own:

```bash
tests/metal/run_broad.sh out/metal/arcxe-metal <arcxe-client> out/metal/card-broad.rec
```

on the machine with the card (a group at a time: `ci`, `mps`, `scenekit`, `spritekit`; about a minute), the same
groups on this Mac with `out/metal/arcxe-metal-ref --ref --only broad --sub <group> --record
out/metal/ref-broad.rec.<group>`, and

```bash
tests/metal/compare_broad.py out/metal/ref-broad.rec out/metal/card-broad.rec --known spritekit.shape.smoothed_edges
```

prints per framework how many cases both machines ran, how many agree, and each that does not (`--software
<reference> <card>` adds the records of Core Image's software renderer, made with `AMT_BROAD_SOFTWARE=1` on each
machine, as a second witness for Core Image). `ARCXE_METAL_TRACE=1` in a program's environment makes the driver
write a line for every pass, draw, dispatch, copy, texture and sampler the program makes, and for every pipeline
state (its functions, how long it took, on which thread).

**The compositor's part** (Core Animation's renderer on a texture of the device, a desktop's layer trees at
2560 x 1440, no window) is the part `compositor`, with a script and a comparison of its own:

```bash
tests/metal/run_compositor.sh out/metal/arcxe-metal <arcxe-client> out/metal/card-comp.rec
```

on the machine with the card (a minute; `AMT_COMPOSITOR_SETTLE=25` in the environment waits for Core Animation's
shaders before the frames are timed, `AMT_COMPOSITOR_PNG=<dir>` writes each case's picture as a PNG; on the card
each case's tree is drawn once before and the frames are compared only once Core Animation has made its
pipelines, `AMT_COMPOSITOR_SCOUT=0` and `AMT_COMPOSITOR_SETTLE_FRAMES=0` leave that out; the script runs the part
a second time in a store of its own that holds what one small case put there, the state stage 19's regression
met), on this
Mac `out/metal/arcxe-metal-ref --ref --only compositor --record out/metal/ref-comp.rec`, and

```bash
tests/metal/compare_compositor.py out/metal/ref-comp.rec out/metal/card-comp.rec --known video709
```

prints per case whether the two pictures are equal, within the case's tolerance or apart, and where (the
records are 365 MB each). `out/metal/arcxe-xlate <libnvmtl_translate.dylib> <library.metallib> -` puts every
function of a compiled library (a framework's own, for one) through the driver's shader path and says for each
whether it has SPIR-V; it needs no device.

**What a compositor asks beyond the renderer** is the part `server` (the queues, events, also between two
processes, the headless switch, the store of shaders, and SkyLight's and CoreDisplay's own pipelines, built from
the libraries where they lie on the machine; nothing of them is copied):

```bash
tests/metal/run_server.sh out/metal/arcxe-metal <arcxe-client> out/metal/card-server.rec
```

on the machine with the card (four minutes, most of it Mesa compiling SkyLight's shadow shaders; it also
reads the gate's own log lines afterwards and fails if any process but the test program was given a device), on
this Mac `out/metal/arcxe-metal-ref --ref --only server --record out/metal/ref-server.rec`, and
`tests/metal/compare.py out/metal/ref-server.rec out/metal/card-server.rec` compares the two. The driver keeps
translated shaders in `~/Library/Caches/ArcXe/shaders` (`ARCXE_METAL_SHADER_STORE=<directory>` puts them
elsewhere, `=0` keeps none; a process of root's keeps none), copies a surface to the card only when its seed has
moved (`ARCXE_METAL_SURFACE_SEED=0`: every time), and with `ARCXE_METAL_TIMES=1` reads the clock around its
draws for the `cost` lines of the part `compositor`.

**A window.** `out/metal/arcxe-metal --window` is the one way of the test program that shows something: a window
of its own with the scene drawn by the device, which closes itself after `--seconds` (20). It has to run inside
a login session; from SSH that is

```bash
tests/metal/run_window.sh out/metal/arcxe-metal <arcxe-client> out/metal/window.out [plain|timer|kill] [window options]
```

run as the user who is logged in at the console (it refuses otherwise). It brings the driver up, publishes the
service until the program has its device, starts the program in the console session (`launchctl asuser`),
watches WindowServer's process ID, the desktop's processes, the reports folders and the driver's memory, and
kills the program and takes the service away at once if WindowServer's process ID changes. The options:
`--view layer|mtkview|skview|scnview`, `--seconds n`, `--size WxH`, `--script resize,move,cover,minimize`,
`--fbonly`, `--capture file.png` (a picture of the program's own window, only if the process already has the
permission to record the screen; it never asks for it). **It puts a window on the screen of whoever sits at that
machine: ask them first.**

**What publishing the service does to the machine.** Every process that uses Metal, WindowServer included, is
told and tries to load the bundle. A process gets a device only if its name is on the list or it has
`ARCXE_METAL=1` in its environment, and WindowServer never. Whether macOS loads the bundle into WindowServer at
all depends on the machine's security settings, which are its owner's: on the A750 machine it did not until its
owner changed the boot arguments, and does since, and either way WindowServer went on as before. That is one
machine: publish it for a short time first and watch.

```bash
tests/metal/publish_desktop.sh 5 <arcxe-client>
```

publishes the service for five seconds (or for as long as a command given after it runs), looks at
WindowServer, Dock, Finder, loginwindow, SystemUIServer and ControlCenter four times a second, takes the service
away at once if one of them changes, and then prints which processes loaded the bundle and what each was told
(the gate writes one line to the system log for each), the kernel's and WindowServer's lines of the time, and
any new report. `out/metal/arcxe-gate-probe <bundle>` asks the bundle what Metal's loader asks it, with no
service at all; `DYLD_INSERT_LIBRARIES=out/metal/libarcxe-gate-probe.dylib ARCXE_GATE_PROBE=<bundle> <program>`
does the same inside another program. `sudo sysctl debug.arcxe_metal=0` takes the service away at once, the
timer takes it away by itself, and after a reboot it is not there.

**The display pipe** (0.10.0; nothing of it reaches the screen or WindowServer). On the machine with the card,
as the user who owns the checkout:

```bash
tests/metal/run_pipe.sh out/metal/arcxe-metal <arcxe-client> off
```

```bash
tests/metal/run_pipe.sh out/metal/arcxe-metal <arcxe-client> agdc 20
```

```bash
tests/metal/run_pipe.sh out/metal/arcxe-metal <arcxe-client> pipe
```

`off` shows that without `pipe=1` nothing of the pipe can be made. `agdc` makes the AGDC object alone for twenty
seconds, prints what is in the registry, what the kernel's GPU wrangler made of it and what the object was
asked, and takes it away. `pipe` makes the object and publishes the accelerator service, and runs the test
program as root in the presentation code's part (`arcxe-metal --only pipe`: the map's questions, a frame the
card drew presented as a transaction and compared by pixel, rectangles and everything the pipe refuses, selector
9, a transaction while the card is busy, many, two clients, a client killed in the middle, a surface freed
before its transaction ends). Each looks at the desktop's processes four times a second and takes everything
away at the first change, and puts the config back at its end. **Each puts something new into the registry of a
running desktop: on a machine where that has not been done, do the first of each with somebody at the screen.**

### A browser

What a browser's GPU process does on the card is checked from this Mac, through the browser's own debugging
interface (`tests/browser/`; Node 22, no packages). The machine with the card needs the bundle installed, the
list and `client-any-user=1` (`sudo package/install.sh --desktop --apps`), somebody logged in at its console,
and passwordless `sudo` for the SSH user.

```bash
tests/browser/chrome.sh user@machine user
```

```bash
ssh -f -N -L 9333:127.0.0.1:9333 user@machine
```

```bash
node tests/browser/cdp.mjs gpu
```

The first starts Google Chrome there in the logged-in user's session with a profile of its own in `/tmp` (as
that user and sandboxed, which is what a person's own Chrome is; `root` and `root-nosandbox` are for finding
out which of the kext's admission, the sandbox and the driver refuses something), the third prints what
`chrome://gpu` shows: the renderer (`ANGLE (Intel, ANGLE Metal Renderer: Intel(R) Arc(tm) A750 Graphics (DG2)
...)`), `displayType` `ANGLE_METAL`, and each feature's state. Then, each an expression that draws, reads back
and says what it read:

```bash
node tests/browser/cdp.mjs eval about:blank "$(cat tests/browser/webgl.js)"
```

```bash
node tests/browser/cdp.mjs eval https://example.com/ "$(cat tests/browser/webgpu.js)"
```

```bash
node tests/browser/cdp.mjs eval about:blank "$(cat tests/browser/canvas2d.js)"
```

```bash
node tests/browser/cdp.mjs eval about:blank "$(cat tests/browser/control-flow.js)"
```

```bash
node tests/browser/conformance.mjs 1.0.4 60 out/webgl-1.0.4.json
```

```bash
node tests/browser/conformance.mjs 2.0.1 90 out/webgl-2-only.json conformance2
```

The last two run Khronos's WebGL conformance tests from their own runner page and print the runner's totals as
they grow: version 1.0.4 whole, and of 2.0.1 the folder that only WebGL 2 has (2.0.1 without a fourth argument
runs WebGL 1's tests again, then dEQP's, which take hours, and that folder last). Two of WebGL 2's pages make
ANGLE say something that Chrome answers with a crash report of its own making, which on the PC ends the GPU
process, with or without this driver (HOW-IT-WORKS.md, "What was not the driver's"); after the second time the
browser switches WebGL off for the page and every later test fails. So for that run the browser is started
with Chrome's switch against it:

```bash
tests/browser/chrome.sh user@machine user 12 -- --disable-dump-without-crashing-on-angle-portability-messages
```

What the driver could not do for the browser is in the system log of that machine
(`log show --last 10m --predicate 'eventMessage CONTAINS "ArcXeMTL"'`); the browser's sandbox logs what it
denies only when the browser is started with `--enable-sandbox-logging` (`chrome.sh ... -- --enable-sandbox-logging`),
and `ARCXE_METAL_VK_ERRORS=1` in the browser's environment makes the driver log Mesa's own words for an error.
Two more switches of the driver's are for telling causes apart: `ARCXE_METAL_LENIENT=0` gives a listed program
nil and an error for a pipeline state the driver cannot make, as the test program gets, instead of a state that
draws nothing (a browser then loses its context, which is how such a shader is found); and
`ARCXE_METAL_FAMILY=common1` makes the device say the GPU family it said before, with which ANGLE does not start
(for WindowServer, which has no environment to set: `desktop-family=1` in the config).
`out/metal/arcxe-xlate <translator> <file.metal> <dir>` translates a shader on this Mac without the card; the
Metal source ANGLE makes of a GLSL shader is what WebGL's `WEBGL_debug_shaders` extension returns. What ANGLE
hands the driver, already compiled, is what the driver's dump writes (`chrome.sh user@machine root-nosandbox 12
ARCXE_METAL_DUMP=/tmp/dump`: the browser's functions are all called `main0`, so a function the translator
refused is also kept as `main0.refused-<n>.ll`), and what Mesa makes of the translator's SPIR-V is printed by
Mesa's own `spirv2nir`, which `ninja -C <anv out dir>/mesa/build src/compiler/spirv/spirv2nir` builds in the
driver's build tree (`MESA_SPIRV_DEBUG=structured` for how it read the control flow).

### WebKit

WebKit's GPU process is checked on the machine with the card itself, as the logged-in user (`tests/webkit/`;
it needs no checkout there: copy the scripts, `out/metal/arcxe-webkit` and `out/metal/arcxe-metal` from
`build/build_metal_tests.sh`, and `tests/browser/webgl.js`, `webgpu.js` and `canvas2d.js` into one folder). The
bundle has to be installed with `--webkit` (`sudo package/install_metal.sh --bundle <bundle> --webkit`), with
the list giving `com.apple.WebKit.GPU` a device and `client-any-user=1`, and the SSH user needs passwordless
`sudo` (`launchctl asuser` and the system log).

```bash
./webkit.sh ./arcxe-webkit canvas2d.js webgl.js webgpu.js
```

runs the three pages in a web view of a program of its own (`--show` puts its window on the screen) and judges
what each read back, then prints what the driver and the sandbox said of WebKit's GPU process meanwhile (counted
lines) and names any crash report of it. To find what WebKit's profile refuses the driver without WebKit, the test
program can run inside that profile:

```bash
./gpu-sandbox.sh ./arcxe-metal --all
```

takes the system's own profile for the GPU process, adds the `write` call for the program's output, applies it
in the program (`arcxe-metal --sandbox`) and prints the sandbox's lines about it; `--report-calls` lets every
system call and Mach trap through and reports those the profile does not list, where a refused one would hang
the program; `--filter` turns on the message filter as WebKit does, for which the script signs a copy of the
program ad hoc with the entitlement WebKit's process has (accepted only where AMFI does not check entitlements).
On a machine whose list has the star, run the test program with `ARCXE_METAL_LENIENT=0`:
otherwise it is a listed program and gets the driver's lenient pipeline states, which one check of `family`
counts as a fault.

### The video engines

The kext sets them up with `media=1` in `/Library/ArcXe/config` (`sudo package/install.sh --desktop --video`
writes it); `sysctl debug.arcxe_media` then reads `offered vcs0:<n>/<m> ...`: each engine's user interrupts and
the clients' contexts on it now. Mesa reaches them through Vulkan Video, which it offers only when it is built with
the codecs and asked for at run time:

```bash
ANV_VIDEO_CODECS=all build/build_anv.sh out/mesa-src/mesa out/mesa-toolchain out/anv-video
```

```bash
clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -Wall -dynamiclib tools/arcxe-vk-icd-shim.c -o out/video/libvulkan.1.dylib
```

The first builds Mesa with H.264 and H.265 beside AV1 and VP9 (without the variable Mesa builds the codecs it
builds by default, AV1 and VP9: Mesa leaves the other two out for the patent licences they may need, and whoever
hands such a build on answers for that). The second is the few lines a program written for a Vulkan loader needs
in the loader's place; a copy of it named `libvulkan.dylib` beside it and `libvulkan_intel.dylib` in the same
directory make that directory what such a program opens (`DYLD_LIBRARY_PATH=<directory>`). In the program's
environment `ANV_DEBUG=video-decode,video-encode` switches Mesa's video queues on.

The program that was tried is ffmpeg 8.0, built on the machine with the card from its source with
`./configure --disable-autodetect --disable-doc --disable-ffplay --disable-debug --enable-vulkan
--extra-cflags=-I<a directory with Mesa's include/vulkan and include/vk_video>` (it needs the headers only, and
opens `libvulkan.dylib` when it runs). With it, an ffmpeg that has software encoders and decoders (Homebrew's) as
the reference, and the clips:

```bash
tests/video/make_clips.sh <clips directory> <reference ffmpeg>
```

```bash
tests/video/decode.sh <ffmpeg with Vulkan> <reference ffmpeg> <driver directory> <clips directory>/h264_*.mp4 <clips directory>/av1_*.mp4
```

```bash
tests/video/encode.sh <ffmpeg with Vulkan> <reference ffmpeg> <driver directory> <clips directory>/raw_1080p.nut
```

`decode.sh` passes a clip when its frames came from the card (it asks for them on the card and fetches them, and
counts the decoders' interrupts in the kext) and each has the hash of the software decode's; `encode.sh` passes an
encoder when a software decoder reads its stream without complaint and the picture's PSNR against the source is
at least 36 dB; with the HuC loaded it also asks each encoder for 4 Mbit/s, constant and variable, and passes
it within 30% of that. H.265 clips are refused by Mesa without the HuC firmware and VP9 clips always,
which the script reports as a failure of that clip. A decode that the card never finishes is ended after `VIDEO_TEST_SECONDS` (120); the kext takes such
a context away after five seconds by itself.

### VideoToolbox

The decoder and the encoder that make the card's video engines VideoToolbox's (HOW-IT-WORKS.md, "VideoToolbox")
are built from `video/` with FFmpeg's source, which this repository does not hold and no script fetches:
`ffmpeg-8.0.tar.xz` from https://ffmpeg.org/releases/ (11 MB), put at `out/ffmpeg/` or named with
`FFMPEG_TARBALL`. They need a Mesa built with the video codecs (above) and the Vulkan headers Mesa has
(`VULKAN_HEADERS`, a directory with `vulkan/` and `vk_video/`):

```bash
build/build_vt.sh out/anv-video/libvulkan_intel.dylib out/vt
```

With `VT_CODECS=av1` in front, and a Mesa built without `ANV_VIDEO_CODECS`, the bundle is for AV1 alone and has
nothing of H.264 or H.265 in it: that is how a release's is built (`VT_CODECS=av1` for `vt_encode.sh` then has
it try AV1 only).

That builds FFmpeg's two libraries with only the three decoders and the three encoders in them (kept for the
next run), then `out/vt/ArcXeVideo.bundle` and the test tools `out/vt/arcxe-vt` and `out/vt/arcxe-vtenc`. The
bundle is not installed by itself; it goes into the Metal bundle, and with that to the machine:

```bash
VIDEO=out/vt/ArcXeVideo.bundle TRANSLATOR=<libnvmtl_translate.dylib> build/build_metal.sh <libvulkan_intel.dylib> out/metal
```

On the machine with the card, with `media=1` and the HuC firmware as for the video engines:

```bash
tests/video/vt.sh <arcxe-vt> <ArcXeVideo.bundle> <clips directory>/*.mp4
```

```bash
tests/video/vt_encode.sh <arcxe-vtenc> <ArcXeVideo.bundle> <reference ffmpeg> <clips directory>/h264_*.mp4 <clips directory>/hevc_main10_1080p.mp4
```

With `installed` in the bundle's place both need nothing but the installed Metal bundle to bring the decoder and
the encoder (the tools ask Metal for its devices first, as a program with a window has); with the bundle named,
they are registered in the test program only and nothing need be installed.

`vt.sh` passes a clip when VideoToolbox says the session's decoder is a hardware one, every sample came back
once and before its call returned, every picture has the MD5 of VideoToolbox's software decoder's for the clip
(`VT_REFERENCE_FFMPEG=<ffmpeg>` gives the reference where VideoToolbox has no software decoder, AV1 on a Mac
without Apple's), decoding synchronously and asynchronously, three sessions in a row give the same pictures, the
kext counted the decoders' interrupts and has no decoder context left afterwards. `arcxe-vt` alone prints one
line per picture (display time and MD5, the bytes ffmpeg's `-f framemd5` hashes for `nv12` and `p010le`) and has
switches for what a session is asked (`--no-hardware`, `--require-hardware`, `--async`, `--temporal`, `--bgra`,
`--skip`, `--repeat`, `--no-hash` for timing).

`vt_encode.sh` encodes each clip to H.264, to H.265 and to AV1 at the default quality, at an average and at a
constant bit rate, with a key picture asked for every 25 pictures and with the bit rate changed twice on the way
(a 10-bit clip to H.265 Main 10 and to AV1 only). A case passes when the encoder was a hardware one, every picture came back
once as a sample before its call returned, the file that `arcxe-vtenc` wrote decodes in software without
complaint to as many pictures as went in, at 36 dB or more against the source (33 at a bit rate), the bit rate
is within 30% of what was asked, the key pictures are where they were asked for, and the kext has no context
left. `arcxe-vtenc` alone takes a movie in and writes one out, with switches for what a session is asked
(`--codec`, `--bitrate`, `--constant`, `--peak`, `--quality`, `--profile`, `--keyint`, `--fps`, `--ten-bit`,
`--bgra`, `--force-key`, `--rate-at`, `--colour`, `--low-latency`). Measuring two files against each other with
ffmpeg needs both on one time base, `settb=1/1000,setpts=N` on each input: otherwise pictures are paired by
their times in two different units and nearly every pair is wrong.

In a program's environment `ARCXE_VIDEO_LOG=1` has the registration, the decoder and the encoder report on stderr
(a session's start; what an encoder was opened as; at a session's end its counts and times), `=2` adds FFmpeg's
own messages; `ARCXE_VIDEO_DECODER=0` keeps the process from registering anything, `ARCXE_VIDEO_ENCODER=0` from
registering the encoders; `ARCXE_VIDEO_DRIVER=<file>` names another Mesa driver. For the whole machine,
`sudo touch /Library/GPUBundles/ArcXeVideo.off` switches both off and removing the file switches them on, for
programs started afterwards. A program without Metal can be given them by inserting the registration:
`DYLD_INSERT_LIBRARIES=<bundle>/Contents/MacOS/ArcXeVideoRegister ffmpeg -hwaccel videotoolbox ...`, or
`... ffmpeg -i <in> -c:v h264_videotoolbox -b:v 4M <out>`.

A browser: start Chrome as in "A browser" above with `ARCXE_VIDEO_LOG=1`; `/tmp/arcxe-chrome.log` then has
`ArcXeVideo: decoder session` and `ArcXeVideo: encoder session` lines, and `sysctl debug.arcxe_media` the engines'
interrupts before and after. To play a clip, open its `file://` address. To encode,
`node cdp.mjs eval file:///tmp/blank.html "$(cat video-encode.js)"` (WebCodecs, H.264 and H.265, each decoded
again and compared with what was drawn). For a call in one page,
`node cdp.mjs eval file:///tmp/blank.html "$(sed s/CODEC/H264/g webrtc-loopback.js)"`, with Chrome started with
`-- --allow-loopback-in-peer-connection --disable-features=WebRtcHideLocalIpsWithMdns` (without them the two ends
of the call never find each other in a browser started this way).

### The conformance tests

```bash
build/build_deqp.sh out/mesa-toolchain out/deqp fetch
```

```bash
build/build_deqp.sh out/mesa-toolchain out/deqp build
```

```bash
build/build_deqp.sh out/mesa-toolchain out/deqp pack
```

The first downloads Khronos's VK-GL-CTS at `vulkan-cts-1.4.6.2` and what it builds with, each at the commit or
with the checksum the suite's own fetch script names (about 85 MB, 1.8 GB on disk, nothing outside `out/deqp`);
the second cross-compiles `deqp-vk` for x86_64 in about seven minutes; the third collects `deqp-vk`, its data,
the case lists of the subset and the scripts into `out/deqp/pack` (110 MB). Copy that directory to the machine
with the card, put `libvulkan_intel.dylib` into it, and there, with passwordless `sudo` for the bring-ups:

```bash
tests/cts/run_subset.sh out/deqp/pack out/deqp/results
```

```bash
python3 tests/cts/summarize.py out/deqp/results --fails out/deqp/results/fails.tsv
```

The first brings the driver up before each of the 21 groups (`level=8 auto=0 client-any-user=1`), runs the
group's cases as the calling user, 500 per `deqp-vk` process under a watchdog, and notes after each group how
much memory the driver has in use and whether `arcxe-client` still passes; group names after the two directories
run only those. It takes about an hour and a half on an A750 (`CTS_JOBS=4` runs four processes at once). The
second prints the table and writes the cases that did not pass. When the first ends, it puts the settings that
were in `/Library/ArcXe/config` back and brings the driver up with them.

## Install (on the machine with the card)

Requirements: macOS 26 or 15 booted by OpenCore, and in the BIOS Above 4G Decoding on and CSM off. **BAR 2 of the
card (video memory) must be smaller than 4 GiB when macOS starts**: with Resizable BAR on, a firmware gives an
A750 an 8 GiB BAR, which macOS's PCI configurator cannot place (the driver then says "BAR 2 (video memory) is not
assigned"). Everything here was run with 256 MiB: Resizable BAR off in the BIOS, or OpenCore's
`ResizeAppleGpuBars` = 0 on a PC; in a virtual machine the hypervisor hides the capability from the guest and the
size is set on the host before the VM starts ([docs/TEST-VM.md](TEST-VM.md)).

OpenCore settings (the test machine needed no change):

| Setting | Value | Why |
|---|---|---|
| `csr-active-config` | kext signing and filesystem protection off (`<03080000>` works, as does the reference's `<430A0000>`) | the kexts are not Apple-signed; `/Library/Extensions` must be writable to install |
| `Misc > Security > SecureBootModel` | `Disabled` | Apple Secure Boot refuses kexts Apple did not sign |
| `Kernel > Quirks > DisableIoMapper` | `true` | levels 2 and up give the card physical addresses of host pages (as the reference driver does) |
| WhateverGreen | no `-wegnoegpu` and no `disable-gpu` property for the card | they hide the card |

Copy the repository (with `out/kexts` built) to that machine, then:

```bash
sudo package/install.sh --dry
```

```bash
sudo package/install.sh
```

`tools/arcxe-bringup.sh level=8 auto=0` (any settings) writes the config, asks for one bring-up, waits for its
end and prints how it ended.

`--dry` runs every check, including a test build of the kernel collection with the new kext, and changes nothing;
it is what caught a kernel symbol macOS 26 does not export before anything was installed. The real run backs up what
it replaces, installs `ArcXe.kext` and the GuC firmware (fetched from kernel.org's linux-firmware; `--firmware
<file>` uses one you have, `--no-firmware` skips it), rebuilds the Auxiliary Kernel Collection and verifies it before
swapping it in. Then restart. `ArcXeFB.kext` is installed only with `--with-fb`.

## Running it

The driver takes its settings from `/Library/ArcXe/config` (lines of `key=number`, root-owned), which can be changed
at any time without touching OpenCore, and it can be run again on the running system:

```bash
printf 'level=2\nauto=0\n' | sudo tee /Library/ArcXe/config
```

```bash
sudo sysctl debug.arcxe_run=1
```

```bash
tools/arcxe-report.sh
```

| Setting | Effect |
|---|---|
| `level=1` (default) | Identify the card, wait for its power controller and memory training, read the memory layout, the global GTT and the firmware's display state. Writes only the GT wake request and the power controller's status mailbox |
| `level=2` | Also map host memory in the global GTT, program WOPCM, load the GuC firmware and ask it for its hwconfig table. Needs the firmware file |
| `level=3` | Also program register steering and PAT, reload the GuC with the full ADS, open its buffer-based message channel, set up the render engine, build one context (page tables in video memory, everything else in host memory) and have the GPU execute a self-test batch that stores a value into a host page. The context is taken back from the GuC afterwards |
| `level=4` | Also manage video memory: create buffers in it (two of them beyond what BAR 2 reaches), check that BAR 2 reads back what is written, build an address space that maps them with 4 KiB, 64 KiB and 2 MiB entries, run a batch from video memory that writes and reads every buffer, check that unmapped addresses read as zero, and replace a mapping while a batch is waiting on the engine. Everything is freed afterwards |
| `level=5` | Also set up the copy engine, register two contexts at once (one per engine) and run a batch in each, make the copy engine's own context (its address space and batch pool in video memory within BAR 2's reach), and with it: clear a buffer the render engine wrote into, copy system memory to video memory and back, and create a buffer for a process where that data was, which must read as zero. The test's buffers are freed afterwards; the copy engine's context stays until the next run |
| `level=6` | Also record the default context image of the render and of the copy engine (two contexts take turns on each engine), hand the images to the GuC, and try the client interface from inside the driver: two clients, buffers, mappings, contexts, jobs and sync objects through the same calls a process makes; the second client must find neither the first one's memory nor the register its context loaded. If all of that passes the device stays up and processes can open it |
| `level=7` | Also take the card's interrupt: mask every interrupt source of the GT, register the card's MSI with macOS, enable the master and watch that nothing arrives; unmask the GuC's interrupt and have it end a wait for a message; unmask the render and copy engines' user interrupts and have each end the wait for a job; then a client inside the driver whose waits sleep until the interrupt. If all of that passes the device serves processes, and every wait for the GuC or for a job sleeps instead of polling |
| `level=8` | Also set up the register state a 3D job relies on, in seven stages: wake every power well and write the GT's workarounds and tunings, reading each back; read back the engines' workarounds; empty the two engines' whitelist slots, write the lists into them and have a client's batches store listed registers before and after; record the default context images again from a workaround batch and look for the context workarounds in the image, in a new context after another has changed them, and in a client's context; program the MOCS table; start the GuC's frequency control and read the frequency idle and under load; install a timer and have it take away a client's job that never ends, then read the engine's workarounds, its whitelist slots and the MOCS table once more after the engine reset that costs. Then serve processes |
| `level=0` | The driver loads and does nothing |
| `auto=0` | Do not run at boot; wait for `sysctl debug.arcxe_run=1` |
| `boot-settle-ms=<n>` | How long a run at boot waits before its first access to the card (default 20000) |
| `boot-heartbeat-s=<n>` | Diagnostics (0.14.1): from the start at boot until n s of uptime (at most 600), also on a boot where the driver then stays off, a trace line about the link above the card when it changes and every 5 s, read from the processor's PCIe port only, nothing of the card. Default 0, off |
| `busmaster=1` | Enable bus mastering before the first register access, as Linux always does |
| `skip-pcode=1`, `settle-ms=<n>`, `fw-timeout-ms=<n>` | Experiments, described at `struct xe_options` in `kexts/ArcXe/core/xe_core.h`: do not ask the power controller for its status; pause n ms before the first GT wake request; how long to wait for a force wake acknowledge (default: Linux's 50 ms) |
| `watch-ms=<n>`, `watch-step-ms=<n>`, `watch-mmio=1` | Before the run, sample the PCI configuration space of the card and of its bridges every `watch-step-ms` (default 50) for n ms and log every change; with `watch-mmio=1` one register of the card is read too. Nothing is written |
| `boot-aer=1`, `boot-aer=2` | Diagnostics: at boot, a trace line for each device from the root port down to the card with its PCIe AER status (sticky: what went wrong before the last warm reset); `2` also clears it. Nothing of the card is read if the root port reports an error in this boot. Default 0, off |
| `stop-after=<n>` | Stop cleanly after stage number n (the stages are numbered in [docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md)); levels 3 to 5 can be walked one stage at a time this way |
| `ggtt-batch=1` | Level 3: run the batch from the global GTT in a context without page tables, the way Linux runs its own first jobs. Tells a page-table problem from a submission problem |
| `simple-ring=1` | Level 3: put only two plain stores around the batch in the context's ring, without the render pipeline's flushes |
| `only-rcs=1`, `skip-reg-sr=1`, `no-slpc=1`, `skip-ct-probe=1`, `no-engine-check=1`, `keep-context=1`, `batch-timeout-ms=<n>`, `guc-log-level=<n>` | Level 3 experiments, described at `struct xe_options` in `kexts/ArcXe/core/xe_core.h` |
| `mem-big-mb=<n>` | Level 4: also map a buffer of n MiB of video memory and have the GPU write and read its first and last page. From 1024 up it is mapped with 1 GiB entries |
| `mem-no-inval=1` | Level 4, a control: change mappings without asking the GuC to invalidate. The last stage must then fail, reporting a stale translation |
| `mem-no-scratch=1`, `mem-ro-batch=1`, `mem-keep=1` | Level 4 experiments: an address space that faults on unmapped addresses instead of ignoring them; the batch mapped read-only; the test's buffers, address space and context left in place until the next run |
| `mig-size-kb=<n>` | Level 5: size of the test's buffers in KiB (default 10304: the copy engine moves at most 8 MiB per job, so three jobs per operation). System memory of twice that size is wired for the copy test |
| `mig-no-clear=1` | Level 5, a control: a buffer for a process is handed out without being cleared. The last stage must then fail, finding the previous buffer's data |
| `mig-no-ccs=1`, `mig-no-identity=1`, `mig-no-lrc-regs=1` | Level 5 experiments: leave the compression metadata alone (no `XY_CTRL_SURF_COPY_BLT`); reach video memory through page-table entries the copy engine writes itself instead of through its map of all video memory; do not load the copy engine's context register (`BLIT_CCTL`) |
| `clients=0` | Level 6: run the driver's own client test but let no process open the device |
| `client-any-user=1` | Level 6: let any user's processes open the device. Without it only an administrator's (root's) can: a process that has the device open can run its own commands on the card and wire system memory |
| `client-empty-lrc=1` | Level 6, a control: contexts start from the empty image, not the recorded default. The isolation stage must then fail: the second client's new context reads the register the first one's loaded (it does, on the model and on the A750) |
| `client-no-fw=1`, `client-job-timeout-ms=<n>`, `client-sysmem-mb=<n>` | Level 6: do not keep the GT awake while clients have contexts (Linux does not); how long a client's job may run before its context is taken away (default 5000); how much system memory all clients' buffers may hold together (default 1024) |
| `irq=0` | Level 7: take no interrupt. The run ends after level 6's stages and every wait polls, as at level 6: the path that was proven first |
| `irq-no-guc=1`, `irq-no-engine=1` | Level 7, controls: leave the GuC's, or the engines', interrupt masked. Stage `irq-guc`, or `irq-engine`, must then fail: what it waited for happened and no interrupt came |
| `wa-no-gt=1`, `wa-no-whitelist=1`, `wa-no-lrc=1`, `no-mocs=1`, `pc-no-start=1`, `no-job-timer=1` | Level 8, controls: leave out what the stage is about (`skip-reg-sr=1` is the control of the engine stage). The stage must then fail. A register keeps what an earlier run wrote, so the controls of stages 39, 40, 42 and 43 mean something only before their stage has passed for the first time since the card was powered up |
| `no-slpc=1` | Level 8: leave the GuC's frequency control off. The GuC is not told of it, stage `guc-pc` passes over it, and the GT stays at the frequency the firmware load asked for |
| `pc-gucrc=1` | Level 8: also hand RC6 to the GuC, as Linux does. Off by default: RC6 is left as the firmware set it up. When RC6 is taken back from the GuC (at the next bring-up, or when the driver stops), `RC_CONTROL` and `RC_STATE` are written back to what they held before the GuC was given it; Linux writes both to zero, which on an A750, whose firmware leaves `RC_STATE` at `0x40000`, would leave RC6 in a state this driver never set up. Run on an A750 with 0.8.0: both registers came back, the GT sleeps as before, and one more register (RC idle hysteresis) stays as the GuC set it |
| `guc-regset-linux=1` | Level 8, an experiment: give the GuC the list of registers Linux `xe` v6.12 gives it (no whitelist slots, no MOCS registers, no steering). On an A750 stage `job-timer` then fails: its engine reset costs five workarounds and the twelve slots |
| `st-go-on=1` | Level 8: a stage that fails does not end the run. The stages after it are tried as well, each failure is logged, and the run ends as failed at the first one and serves nobody. For finding out in one run what a card makes of every stage |
| `pc-wait-ms=<n>` | Level 8: how long the GuC's frequency control is given to report itself running (default: Linux's 5 ms; an A750 takes 0.5 to 0.75 ms) |
| `low-latency=<n>` | 0.26.0, Linux's low-latency hint (in Linux since after v6.12). `1`, the default: a process's queue made with `DRM_XE_EXEC_QUEUE_LOW_LATENCY_HINT` is one whose work the GuC is told to answer with a high frequency at once, the GuC is given the strategy that acts on it, and the device says it takes the hint (Mesa gives it where its option `force_guc_low_latency` is true, which it is not by default, here as on Linux). `2`: every process's queue is such a queue, asked for or not. `0`: none is, the GuC is told nothing of it, and the device says it takes no hint, as with Linux v6.12. What it changes on an A750 was not settled ([RECORD.md](RECORD.md#what-the-card-showed-when-it-was-timed)). Beside it, not a config key: `sysctl debug.arcxe_freq` reads the frequency the GT runs at now, in MHz (0: it sleeps), and `sudo sysctl debug.arcxe_freq=<MHz>` sets the lowest frequency the GuC may choose until the next restart (`=0`: what it was) |
| `media=1` | 0.27.0, after level 8's stages: the video engines (`kexts/ArcXe/core/xe_media.c`). Every decoder and enhancer the card's fuses leave is set up in its own power well and its user interrupt unmasked (stage `media-engines`), runs a batch from the global GTT with only the GT's wells held (`media-batch`), each of the two classes gets its default context image, recorded on its first engine and tried on every engine of the class (`media-lrc`), and a client inside the driver is told of the engines, makes a context on each and runs a batch through its page tables, and contexts that name every decoder are spread over them (`media-client`). From then on processes are told of the engines and may make contexts on them: a context that names several engines of a class is put on the one with the fewest clients' contexts. A stage that fails does not fail the bring-up: what the stages set up is taken away and the driver serves without video engines. `sysctl debug.arcxe_media` says how it stands (`offered, HuC` or `offered, no HuC`), `ArcXeMedia` in the registry what the stages did. 0.28.0, a fifth stage, `media-huc`: if `/Library/ArcXe/firmware/i915/dg2_huc_gsc.bin` is there (`package/huc_fetch.sh`), the card's GSC is given 4 MiB of video memory, told they are ready, and asked over HECI to load and verify the image; clients are then told a HuC runs. The last 8 MiB of video memory the CPU reaches are kept for it from the start, the same at every bring-up. If it fails the video engines are offered without the HuC |
| `media-no-huc=1` | The HuC is not asked for and no video memory is kept for it: the video engines as 0.27.0 had them |
| `media-no-irq=1`, `media-no-lrc=1` | Controls of the media stages: the video engines' interrupts stay masked, and stage `media-batch` must fail; no default image is recorded for their classes, and stage `media-lrc` must fail. Either way the driver then serves without video engines |
| `metal=1` | Allow the service Metal looks for (0.9.0). It is still not published: that takes a bring-up asked for by hand that ended serving, and then `sudo sysctl debug.arcxe_metal=<seconds>` (up to 3600), which publishes it for that long; `=0` takes it away, and reading the sysctl gives the seconds left. Every bring-up and the driver's stop take it away, and a run at boot never allows it. While it is published, Metal in every process finds `ArcXeMTLDriver.bundle` ([Metal](#the-metal-driver)) |
| `pipe=1` | Allow the display pipe (0.10.0; [docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 9). Nothing is there by it alone. After a bring-up asked for by hand that ended serving: `sudo sysctl debug.arcxe_agdc=<seconds>` (up to 3600) makes the AGDC object for that long, `=0` takes it away, reading gives the seconds left; and while the accelerator service is published (`metal=1`, `debug.arcxe_metal`) it answers `IOServiceOpen` type 4, the pipe's client, to root's processes. Every bring-up and the driver's stop take all of it away, and a run at boot never allows it. WindowServer cannot open either: the object lets no task in, and the client is root's. `ioreg -r -c ArcXe` shows it under `ArcXePipe` |
| `desktop=1` | 0.16.0: at every boot whose bring-up runs to the end (level 8, `auto=1`, the boot guard open), the session for WindowServer: the accelerator service from the start of the boot, a Metal device for the first WindowServer of the boot, and the display pipe on the framebuffer ArcXeFB published. The setting stays in the file (the three `...-at-boot=1` marks give the same to one boot and are removed). Its brake: after two sessions in a row whose WindowServer ended within 20 s of taking the device, no session is offered until `/Library/ArcXe/desktop-guard` is removed (`install.sh` does). `package/install.sh --desktop` writes it with `level=8 auto=1 boot-settle-ms=2000` |
| `metal-at-boot=1`, `windowserver-at-boot=1`, `pipe-at-boot=1` | The one-shot boot experiment: removed from the file before anything is published, then one session for this boot, bound to one WindowServer (`kexts/ArcXe/arcxe_boot.h`): the service at boot, its Metal grant, and the display pipe with its AGDC object made before IOPresentment's map. Only if this boot's bring-up will run (`auto=1`, the boot guard open) |
| `boot-rehearsal=1` | With `metal=1` and `pipe=1`, after a bring-up by hand: the same session at once, bound to the test program `arcxe-rehearse` instead of WindowServer (`tests/metal/run_lifecycle.sh`) |
| `display=1` | Mode setting (`kexts/ArcXe/core/xe_display.h`): after a bring-up that got as far as level 4, bring the card's display engine up, look for a monitor (DisplayPort, and HDMI on a port the configuration table calls HDMI only) and light it at its preferred mode with a test picture. Only on a card no firmware lit: a pipe a firmware left running is the framebuffer driver's picture, taken over only with `display-takeover=1`. `sudo sysctl debug.arcxe_display=<words>` does the same by hand after such a bring-up (the words are listed at the top of `kexts/ArcXe/ArcXe.cpp`) |
| `display-width=<n>`, `display-height=<n>`, `display-hz=<n>`, `display-bpc=10`, `display-port=<n>` | The mode `display=1` lights instead of the preferred one, and the port (1 to 5: A, B, C, D, TC1) |
| `display-mirror=1` | With `display=1`, where the boot console is on another display adapter (a virtual machine): no test picture; the framebuffer has the console's size and the console's screen is copied to it, sixty times a second at most and only when it changed |
| `display-takeover=1` | With `display=1`, on a card a firmware lit and whose picture ArcXeFB adopted (a PC): the firmware's pipe is switched off and the monitor lit again by this driver at the desktop's size, with the framebuffer in the memory the firmware's was in; the screen is dark for the length of a mode set |
| `display-modes=1` | With that: ArcXeFB offers macOS the monitor's modes and its EDID instead of the one mode it adopted, and a mode chosen in System Settings is set by this driver |
| `display-heads=2`, `display-heads=3`, `display-heads=4` | With `display=1`, `display-takeover=1` and `display-modes=1`: ArcXeFB is asked early at boot for a second (third, fourth) framebuffer, offline until this driver has lit a monitor on its second head (pipe C), third (pipe D) or fourth (pipe B; ArcXe 0.30.0). Each head takes the first monitor in port order that no other head has, DisplayPort before HDMI. With 4 the first head has one slice of the data buffer from the start, so that pipe B can come beside it. Default 1 |
| `display-place-mb=<32..64>` | ArcXe 0.30.0: the memory kept for each further head's screen, where the default (32 MiB, enough for 3840 x 2160; 64 MiB on a card with 1 GiB or more of BAR 2) is not what is wanted. All the screens together stay within half of BAR 2, else it is 32 |
| `display-force-port=<n>` | That port's hot-plug pin (1 to 5: A, B, C, D, TC1) is taken as up whatever it says, so that a monitor whose pin never comes up is read and lit (Linux's `video=<connector>:e`). Not needed for an HDMI port since ArcXe 0.30.0, which asks such a port over its DDC pins |
| `display-hotplug=1` | With `display-modes=1`: once ArcXeFB has the monitor's modes, the hot-plug pins are looked at four times a second (`kexts/ArcXe/arcxe_hotplug.h`). A monitor unplugged: its head goes dark and macOS is told the display is disconnected, except for the last display macOS has, which is never taken away. A monitor plugged in on a port no head shows: a head that shows nothing lights it and macOS is told a display is connected. No display interrupt is taken |
| `display-flip=1` | With `display-takeover=1` and `desktop=1`: a frame the desktop's compositor drew on the card is shown where it was drawn (the head's plane is pointed at it instead of the frame being copied), and the pointer is on the card's cursor plane. A head this driver did not light, or a surface that is not the screen's size, is copied as before |
| `desktop-family=<n>` | 0.29.0, with `desktop=1`: the GPU family the desktop's compositor is told its Metal device is of. 3, or no line: Metal3, as every program is told. 2: up to Mac2. 1: Common1 alone, the answer until 0.29.0, with which Core Animation draws with its functions for floats. Nothing in the kernel depends on it: the number is the entry `DesktopFamily` of the registry property `ArcXePipe`, which the Metal driver in WindowServer reads (`metal/driver/axm_pipe.h`); `tools/arcxe-report.sh` prints the answer WindowServer's device gives |
| boot-arg `-arcxeoff` | The kexts do not attach to the card at all |
| boot-arg `arcxefb=1` | `ArcXeFB.kext` (installed with `--with-fb`) takes the display the firmware lit on the card; with WhateverGreen loaded it also needs `gfxrst=4` |
| boot-arg `arcxefb=2` | The same, and a boot console that lies on another display adapter is taken too (0.3.0: the card in a virtual machine, the console on the emulated adapter), with that adapter held so that Apple's firmware framebuffer does not also drive it |
| boot-arg `arcxe=<n>` | The level, when the config file does not give one |

(Corrected 2026-12-04: the rows from `busmaster=1` to `boot-aer=1`, `boot-aer=2` and from the three `...-at-boot=1`
marks to `display-flip=1` were not in this table; the kext reads each of them, and `kexts/ArcXe/ArcXe.cpp`, lines
23-138, describes every key of the config file.)

The report shows the stage reached, everything read from the card, the driver's log, and the trace.
`ArcXeStage = "guc-hwconfig"` after a level 2 run means the GuC is running authenticated firmware and wrote into
host memory through the global GTT: the card is alive under macOS. `ArcXeStage = "first-batch"` after a level 3 run
(with `ArcXeBatch` showing the value stored and found) means the render engine executed commands this driver gave
it, through page tables this driver built. `ArcXeStage = "memory-rebind"` after a level 4 run (with `ArcXeMemory`
showing the values checked and none wrong) means the GPU read and wrote video memory through every kind of mapping
and followed a mapping that changed under it. `ArcXeStage = "migrate-fresh"` after a level 5 run (with
`ArcXeMigrate` showing what the copy engine cleared and copied, and no value wrong) means two engines ran contexts
side by side, the copy engine cleared and copied memory the CPU cannot reach, and a new buffer for a process came
back as zeroes. `ArcXeStage = "client-close"` after a level 6 run (with `ArcXeClients` showing the test's results and
`ArcXeServing = Yes`) means contexts start from recorded images, two clients ran jobs through the calls and were
kept apart, and the device is open to processes. While it is, `sysctl debug.arcxe_run=1` is refused as long as a
process has the device open. `ArcXeStage = "irq-client"` after a level 7 run means the card's interrupt is taken
and proven: `ArcXeInterrupts` shows how many arrived from the GuC and from each engine, how many sleeps an
interrupt ended and how many the clock, and `FoundPendingByClock` and `FoundUnannouncedByClock`, which count lost
interrupts and must be 0. `ArcXeStage = "job-timer"` after a level 8 run means the card is set up as Linux sets
it up before its first job, and that a job which never ends no longer needs somebody to wait for it:
`ArcXeStepping` says which stepping the tables were matched against, and `ArcXeRegisterState` what each stage
wrote, read back and found (registers per list, whitelist slots, context registers in the image and in a
client's context, state instructions, MOCS registers, the frequencies, the timer's counts, what was still in
place after the engine reset, and the three `GTRegistersUnset...` counts: what the card had not kept).

### From a process (levels 6 to 9)

```bash
clang -O2 -Wall -Ikexts/ArcXe -Ivendor/linux/include/uapi/drm tools/arcxe-client.c -framework IOKit -framework CoreFoundation -o out/arcxe-client
```

```bash
sudo out/arcxe-client
```

`arcxe-client` opens the driver the way a Mesa port would, asks every device query, makes buffers, maps them into
itself (one of them twice, giving one view back: ArcXe 0.8.0 fails that, 0.8.1 does not), binds them, creates contexts and runs batches it wrote; a second connection checks that it sees nothing of
the first. Its first line says whether the driver's waits sleep until the card's interrupt (level 7) or poll. `--hang`, `--hang-noarb`, `--hang-alone` and `--fault` add jobs that never end or fault (the driver
must take the context away and nothing else); `--leak` and `--die-waiting` exit without giving anything back,
the second with a job still on the engine. From level 8 on, `--fault` no longer faults on an A750: every address
space there has scratch (Wa_14016763929), so a batch at an address where nothing is runs through zeroes and loses
its context when its time is up, after about 5 s. `--gap <us>` leaves that long between two jobs of the latency
test and says how the jobs' times are spread. `--srm <reg,reg,..>` (`--srm-copy` for the copy engine, `--lri
<reg=value,..>` to load registers first) runs one batch that stores the named registers over markers and prints
what came back: what the card lets a process's batch read. The calls are Linux's: the selector
of `IOConnectCallMethod` is the number of the Linux ioctl, the structure is Linux's, and the one scalar that comes
back is what `errno` would be ([arcxe_uapi.h](../kexts/ArcXe/arcxe_uapi.h)). Three things differ from Linux and are
ArcXe's own calls: mapping a buffer into the process (there is no `mmap` on a connection), unmapping it, and
reading the driver's clock, on which absolute timeouts are measured.

`arcxe-client --anv` (ArcXe 0.8.0) makes instead the calls Mesa's Vulkan driver makes, in its order and with
its arguments ([tools/arcxe-anv.h](../tools/arcxe-anv.h), and the table in
[docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md)): the device questions, a device creation with the null heap, bind
timeline, queues and bind queues, submits that wait for and signal timeline semaphores and fences, a sparse
resource, a host pointer, payload copies, timestamps, and the teardown. `--anv-frames <n>` sets how many submits
its frame loop makes, `--anv-loop <n>` runs the whole sequence n times on connections of their own,
`--anv-shared` is for running it beside other processes (how much memory the whole device has in use is then
not compared with what it was), and
`--anv-hold` and `--anv-die-waiting` exit in the middle without giving anything back, the second with a thread
waiting for a timeline point that a job which never ends was to signal: the driver must take it all back.

A level 3 run writes more of the card than the levels below it (the render engine's registers, PAT, video memory
for page tables). A level 4 run writes video memory in two places: page tables and test buffers within the top
6 MiB of what BAR 2 reaches, and a few values near the top of video memory (and in the `mem-big-mb` buffer, placed
below that). A level 5 run also writes the copy engine's registers, and in video memory: 192 KiB for the copy
engine's page tables and batches and 64 KiB for the test's batches within BAR 2's reach, two test buffers
(`mig-size-kb` each) at the top of video memory, and their compression metadata, which the card keeps beyond the
usable part. The first 32 MiB, where the firmware keeps the picture, are never handed out. Levels 1 to 6 have no
interrupt handler and enable no interrupt. A level 7 run writes the GT's interrupt registers (the two master
registers, the enables and masks of the engines and of the GuC, the identity registers), masks GU misc and the
PCU as Linux does, and has macOS switch the card's MSI on; the display engine's interrupt registers are not
touched. A level 8 run writes thirteen registers of the GT (clock gates, cache and TLB controls, one register of
each decoder that the fuses leave, for which it wakes the media engines' power wells), one clock gate of the card
itself (`XEHP_CLOCK_GATE_DIS`), the twelve `RING_FORCE_TO_NONPRIV` slots of the render and of the copy engine, the
32 `LNCFCMOCS` registers and, through contexts, the eight context registers of the render pipeline and
`BLIT_CCTL`; it starts the GuC's frequency control, after which the GuC, not the driver, sets the GT's frequency;
and it resets the render engine once (the self-test's job that never ends). RC6 is not touched. If the machine
freezes during a run, reset it: the trace says where it was.

On screen nothing changes at these levels: macOS still draws in software into the firmware's framebuffer.

### The trace and the boot guard

Every step of a run is appended to `/Library/ArcXe/trace.log` and forced onto the disk before the step runs, so a
machine that freezes says where it was: an attempt with a `== begin` line and no `== end` froze at its last line.
The driver does not touch the card unless it can write that file. When the last attempt at boot never ended, the
driver stays off at later boots until the trace is removed or `install.sh` is run again; a run asked for through the
sysctl is not held back. No NVRAM is used.

### If the machine hangs at boot

Find out first whether the driver has anything to do with it. macOS starts a new log file a few seconds into every
boot, and a boot that dies seconds later leaves it empty:

```bash
sudo ls -lT /var/db/diagnostics/Persist | awk '$5 == 0'
```

On the A750 test machine about half of all boots hung this way, and the list showed that they had been doing so
since before the driver was first installed; with the driver present, hangs happened equally while it was waiting
and while it was switched off. Several hours went into driver changes before that list was looked at.

That list must still be compared across changes, not only against the driver's first install: on 2026-11-18 it
showed 2 of 12 boots lost in the night before `ArcXeFB.kext` was installed, and 20 of 30 after, including boots on
which ArcXe itself was off. A boot that dies leaves
no log of its last 10–20 seconds; the trace does, since it is forced to disk line by line, and `boot-heartbeat-s=120`
in the config (ArcXe 0.14.1) adds a line about the link to the card every few seconds of the first two minutes,
read from the processor's PCIe port only. When the screen freezes, see whether the machine still answers
`ping` or SSH before it is reset.

- `-arcxeoff` in boot-args, or `level=0` in the config file, keeps the driver off the card.
- Safe mode (boot-arg `-x`) starts macOS without any third-party kext.

```bash
sudo package/uninstall.sh
```

## What is left

In the order they depend on each other:

1. **Submission, the rest of it**: a scheduler in front of the GuC (a job goes into its context's ring at once;
   one that must wait for another is retried, now after a sleep rather than a pause), the compute
   engines (their workarounds and whitelists are worked out and the GuC is given them, but the engines are not set
   up, so nothing of theirs is written) and their interrupts, and engine reset handling beyond taking the context
   away. **The video engines are there since ArcXe 0.27.0** (`media=1`; [HOW-IT-WORKS.md](HOW-IT-WORKS.md),
   "The video engines"). **The HuC firmware is loaded since 0.28.0**, by the
   card's GSC over HECI ("The HuC, through the GSC" there). What they leave, in the order it would be built:
   macOS's own video path (VideoToolbox finds its decoders and encoders elsewhere, and nothing here tells it of
   the card); VP9 decode, which Mesa's code got wrong on this card and which is switched off in the patch; the
   HECI interface's interrupt (the client looks at the registers until its answer is there), and a HuC load that
   does not hold the bring-up's thread for its 0.6 s; a queue the GuC places anew for every job, as Linux has it,
   instead of one placed when it is made. The compute engines are what the conformance tests miss most: ANV makes its compute queues of them, and
   15,417 cases of the subset that was run want such a queue. Open from level 8: after a GT reset the device is wedged, so nothing writes the workarounds, the
   whitelists and the MOCS table again as Linux's restart does; `XEHP_SQCM` loses its tuning bit on the A750
   when the GT sleeps, and it was not looked at whether it keeps it with RC6 under the GuC; and when RC6 is
   taken back from the GuC, the RC idle hysteresis register stays as the GuC set it.
2. **Memory, the rest of it**: (since 0.21.0 half of the video memory the CPU reaches is kept for page tables,
   and a mappable buffer that may lie in system memory goes there once only that half is left; what follows is
   what would make that unnecessary) moving buffers out of video memory when it is full (and with that, saving and
   restoring their compression metadata, and mapping a buffer that lies beyond BAR 2 into a process), page-table
   updates through the copy engine, and operations that complete later instead of being waited for (since 0.26.0
   a process's new mapping is no longer announced to the GuC and waited for, and the tables are read from a copy
   in the driver's memory; a removed mapping and a new buffer's clear still wait). Open from
   level 9: mappings are a sorted list, which will want an interval tree once an application has tens of
   thousands of them; a `MAP` over something leaves the range unmapped for a moment between taking the old
   mapping out and putting the new one in, where Linux makes one update of both; a host pointer's pages stay
   pinned for the mapping's life, where Linux follows the process's address space.
3. **The rest of Linux's `xe` interface**: what ANV does not call (user fences, parallel queues, long-running
   address spaces, prefetch) and the OA interface behind `VK_KHR_performance_query`. Whether a later Mesa needs
   any of it, or the calls that are newer than Linux v6.12, is to be read off Mesa again when it is ported.
4. **Mesa ANV for macOS, the rest of it**: the driver builds and runs headless, and a subset of Khronos's
   conformance tests passes on it ([RECORD.md](RECORD.md#what-the-conformance-tests-showed)), with a job that hangs and a lost device among what was tried. Open:
   the other 92% of the suite, and the same subset run on Linux on this card to compare with; compute queues,
   which wait for the compute engines of item 1 (15,417 cases of the subset want one); many buffers and many
   mappings at once (level 9's open points: a sorted list of mappings, pinned host pointers; no case of the
   subset was slow enough to show them); and a surface. (Mesa's on-disk shader cache is compiled in since
   stage 19 and off by itself: the Metal driver switches it on for its own process, `arcxe-vk` and the
   conformance tests run without it as before.)
5. **Metal, the rest of it.** A Metal program does what the status table of [RECORD.md](RECORD.md#status) lists, Apple's frameworks draw through
   it, broadly, a window of the test program's own is drawn by the card, and Core Animation's renderer draws a
   desktop's layer trees on it; and since 2026-11-29 a browser's GPU process draws through it, with the device
   saying GPU family Mac2 ([HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 8, "What the device says of itself" and
   "A browser's GPU process on the card"), and since 2026-12-05 GPU family Metal3 (section 8, "Metal 3":
   tessellation, mesh shaders, ray tracing, function tables, binary archives, fast resource loading). Open, in
   the order they could be taken: **what Metal 3 left** (its section's "Not there": intersection functions of a
   program's own, without which bounding boxes are never hit; what the translator's mesh lowering does not take,
   a primitive's layer, viewport and "culled" among it; instance descriptors written by the card; patches drawn
   with their arguments in a buffer; dynamic libraries; rasterization rate maps, vertex amplification, counters,
   sparse textures); an indirect command buffer that a function fills on the card;
   **what programs find**: each new program brings shaders nobody here wrote (one that does
   not translate draws nothing in a listed program, and says so; Core Animation's `Tc33Xh_Isrc` was one, and
   kept WindowServer on Common1 until 2026-12-05); **what Metal's base class says for the device since it
   claims Mac2**: 62 yes-or-no properties that are not public and that the driver did not answer itself became
   yes; gone through on 2026-12-05, 16 are answered no by the driver since, 16 have a test (one of them,
   `min_lod_clamp()`, after a fix in the translator), two are Core
   Animation's SIMD questions, and 28 are open, each with what would settle it
   ([HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 9, "The desktop on Metal 3"); **every program** (since 2026-11-30 the list
   may say so, and a session and 38 applications ran so for minutes: [HOW-IT-WORKS.md](HOW-IT-WORKS.md), section
   8, "Every program on the card"): somebody working in those programs and looking at them, for hours; what
   AvatarKit still misses (an sRGB texture written by a kernel, which needs the function to
   convert as it writes; a kernel's stage input of its `blend_generic` kind; whether its tessellation draws now
   was not looked at); tiled textures, which answer nil; **WebKit's GPU process** (since release 0.25.0, ArcXe 0.25.0, it
   draws on the card with `install_metal.sh --webkit`: [HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 8, "WebKit's
   GPU process"): Safari itself, Mail and pages from the web, for longer than seconds; the
   device still says it is headless to every program but WindowServer; a place a sandboxed process
   may keep translated shaders in (WebKit's GPU process has one since 0.25.0, Chrome's has none); programs that ask
   for Metal 3 by name, none of which has been run on the card yet; what a layer may ask that is not there (presenting at schedule time through the drawable's event, the
   extended-range formats, a display link of its own); programs other than the test program and the frameworks
   it calls, which will find what those did not; time: on a machine whose WindowServer has no GPU driver a
   presented frame reports no time and everything ran at about 30 frames a second (CoreDisplay puts 33 ms where
   a framebuffer gives no blank period); and cost: a draw costs what Mesa does for it (2,400 layers: 21 ms a
   frame). (What Mesa compiles is kept on disk since stage 19: a renderer's ten seconds and a large shadow's
   22 are paid once for a build and a user.)
6. **WindowServer compositing on the card: the first frames are there, the desktop is not.** On 2026-11-28, in the
   test VM, a WindowServer started by the one-shot boot session composited the login window with the Metal
   compositor on the A750 and the display pipe copied 6,813 frames of it to the screen in 158 s.
   What it took beyond 0.14.0: the project's framebuffer on the
   screen the desktop is on (in the VM the emulated adapter's: ArcXeFB 0.3.0, `arcxefb=2`), the pipe's
   destination there (ArcXe 0.15.0), and two methods in the Metal driver through which Metal finds a device for
   an accelerator's registry ID (`_deviceWrapper`), without which CoreDisplay asserts. Open, in order: somebody
   logging in on it and using it (windows, video, hours), with what that shows (two methods the compositor asked
   for are already known to be missing, and seven transactions failed); the pipe's counts while it runs; a
   session that is there at every boot instead of by a mark for one; what the copy costs (43 frames a second at
   2560 x 1600, each waiting for the card and then copied by the CPU); the 60 s WindowServer waits at boot in the
   VM. WindowServer chooses its compositor at start and its end ends the login session, so each of these is
   still a boot. An IOAcceleratorFamily2 implementation is still large and unnecessary for a copying-pipe
   desktop. (Since release 0.22.0 the pipe need not copy: on a head the driver itself lit, `display-flip=1`
   has it point the display's plane at the image a frame was drawn into, item 7 (e).
   It copies as installed, and always in a virtual machine.) **Since release 0.29.0 (2026-12-05) the
   desktop's compositor is told GPU family Metal3**, as every program is, and Core Animation draws with its
   functions for halves ([HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 9, "The desktop on Metal 3";
   `desktop-family=1` in the config is the way back). What that leaves: somebody looking at the picture and
   working on it for hours, more than one monitor, the virtual machine, the pipe part of the test program with
   the answer, and what SkyLight decides by among the properties Metal's base class answers for a device of Mac2.
7. **Display.** `ArcXeFB` adopts a picture somebody else lit (the firmware's on a PC, the emulated adapter's in
   a virtual machine). Since 0.17.0 the driver can light the card's own DisplayPort
   output itself ([HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 3a), and since 0.18.0, on a PC, under the desktop:
   it takes the firmware's picture over with its framebuffer in the firmware's own memory, hands `ArcXeFB` the
   monitor's modes and EDID, and sets the mode macOS chooses.
   What is missing, in the order it would be built: (a) **the same in a virtual
   machine**, where the framebuffer macOS sees is the emulated adapter's memory and would have to move to the
   card's (there the desktop is still copied to the card's output, `display-mirror=1`); (b) a take-over without
   the dark second (adopting the firmware's link as it is, as Linux's fast boot does), and a way back when the
   first mode set of a take-over fails; (c) hot-plug as an interrupt (since 0.20.0 the pins are looked at four
   times a second, `display-hotplug=1`, and a link is trained anew when the monitor asks, by a full mode set;
   what is left of (c) is the interrupt, and a retraining without the dark
   of a mode set); (d) HDMI (**there since release 0.24.0**, ArcXe 0.23.0: DDC over GMBUS,
   Linux's HDMI PLL settings, up to 340 MHz; **since release 0.30.0**: HDMI 2.0's scrambling up
   to 600 MHz, a PLL setting computed for any clock, and an HDMI port whose hot-plug pin does not rise found
   over its DDC pins; what is left is audio, deep colour, HDMI 2.1's FRL, and a real cable pulled and put back,
   which nobody has done yet); (e) the vertical blank interrupt (the framebuffer's vertical blank is a
   timer at the mode's rate, not the pipe's; **the cursor plane and a flip instead of a copy are there since
   release 0.22.0**, ArcXe 0.22.0 and ArcXeFB 0.8.0 with `display-flip=1`, run on one PC;
   what that leaves is an image the plane reads that is tiled, not linear,
   the formats beyond four bytes a pixel, and a number for what it buys); (f) scaled and HiDPI modes through the pipe's scaler (**there since release 0.30.0**, ArcXeFB 0.11.0: macOS
   installs its scaled sizes and the driver sets them; what is left is a framebuffer larger than a head's 32 MiB
   on a card with a 256 MiB BAR, and the doubled sizes on monitors macOS does not take as dense, which need a
   display override), 10 bits a
   colour from macOS; (g) sleep and wake (**there since release 0.24.0**, ArcXe 0.24.0 and ArcXeFB 0.10.0:
   the card's state kept across a system sleep and the desktop back after it, run on one PC,
   including three 3-minute sleeps in which the card lost its power. That PC needed a diagnostic kext,
   WakeDiag (not in the repository since 2026-12-04), to keep its CPU's USB controllers from waking it within
   seconds; see [HOW-IT-WORKS.md](HOW-IT-WORKS.md), "System sleep and
   wake". What is left: a lasting fix for that PC's instant wake, longer and repeated sleeps, the mappings
   processes hold kept away during the sleep, a sleep during the bring-up, the monitors switched off at display sleep, and hibernation). **A second monitor** is there since 0.19.0 (`display-heads=2`: a second head on pipe C, a second
   framebuffer, a second screen of the display pipe): two
   DisplayPort monitors that are both plugged in at boot, or (0.20.0, `display-hotplug=1`) plugged in later. What
   that leaves: a third (**there since release 0.24.0**, `display-heads=3`, pipe D), a fourth (**there since release 0.30.0**, `display-heads=4`, pipe B: every connector of an A750 lit at once), a mode larger than the 32 MiB kept for the second screen, `system_profiler` naming both
   displays, one copying thread for two screens, and why WindowServer aborts when macOS has no display at all
   (the driver keeps the last one for that reason).

## Licence and credits

MIT (see `LICENSE`). The bring-up logic is ported from the Linux `xe` and `i915` drivers, Copyright © Intel
Corporation, MIT; `vendor/linux/` holds their headers unmodified. `anv/` holds changes to Mesa (MIT,
`licenses/Mesa-license.rst`); Mesa itself is not in this repository, and neither are the tools its build uses. The architecture, the kext mechanics and the
install procedure follow [nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver); no code
under its own (PolyForm Noncommercial) licence is taken from it. One directory is not MIT: **`translator/` is
LGPL-3.0-or-later** (metal2vulkan by Anees Iqbal, with NullMoth's changes; `translator/LICENSE`), copied from that
repository, with this project's changes under the same licence (`NOTICE` lists them). It is built as a library of its own that the Metal driver loads, so the licence covers that
library and nothing else here; the Metal driver in `metal/` is this project's own and MIT. The GuC firmware is
Intel's and is not in this repository. See `NOTICE`.
