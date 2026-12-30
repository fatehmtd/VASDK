# Using VASDK in your project

*How another project gets VASDK: from source with CMake, or as the prebuilt C library through `find_package`, pkg-config or a package. The CMake side is [`cmake/`](../cmake/) and [`CMakePresets.json`](../CMakePresets.json); the C library's headers are [`VASDK/include/VASDK/c/`](../VASDK/include/VASDK/c/). [Building VASDK](building.md) covers building the repository itself.*

VASDK comes in two forms:

| Form | What you link | Interface | When |
| --- | --- | --- | --- |
| **The C library**, `vasdk_c` | `VASDK::c` | The [C API](reference/c-api.md): `vasdk.h`, `vasdk_providers.h`, and `vasdk.hpp`, its header-only C++ form. A binary interface with [compatibility rules](#versions-and-compatibility) | Prebuilt packages, other languages, and any project that wants one shared library and no C++ ABI concerns |
| **The C++ libraries**, from source or an install | `VASDK::VASDK`, `VASDK::providers`, `VASDK::<provider>` | Everything: frames, processors, pipelines, providers, the engine | A C++ app that writes its own processors or providers, and builds VASDK alongside itself or against the same installed dependencies |

The C library is one shared library: the C API and every provider of its build, with their dependencies (protobuf, abseil, spdlog, curl) linked in and hidden. It exports the `vasdk_*` functions and nothing else, so it can't clash with another protobuf or spdlog in your program. This is what the Python and Kotlin bindings load, and what the release archives and packages ship. This is the pattern ONNX Runtime and sherpa-onnx follow too: a C ABI, with languages layered on top.

The C++ API depends on protobuf, spdlog and nlohmann/json in its public headers. That means your program must build against the same versions VASDK did. Two ways give you that:

- **From source** (FetchContent, `add_subdirectory`): VASDK builds inside your project, with its dependencies. This works with any dependency source.
- **From an install** (`find_package(VASDK COMPONENTS cpp)`): VASDK was built against installed packages (Conan, a distro), and your program finds the same ones. See [The C++ libraries from an install](#the-c-libraries-from-an-install).

```mermaid
flowchart LR
    subgraph source["From source (CMake)"]
        A["add_subdirectory / FetchContent"] --> CPP["VASDK::VASDK + VASDK::providers<br/>(C++ API, static)"]
        A --> C1["VASDK::c"]
    end
    subgraph binary["Prebuilt"]
        P["cmake --install, release archive,<br/>package manager"] --> C2["VASDK::c<br/>find_package / pkg-config"]
        P -- "component vasdk_cpp_development,<br/>dependencies from installed packages" --> CPP2["VASDK::VASDK + VASDK::providers<br/>find_package(VASDK COMPONENTS cpp)"]
    end
    C1 & C2 --> L["libvasdk_c: C API + providers,<br/>exports vasdk_* only"]
    L --> B["Python, Kotlin/JVM, Android,<br/>any language with a C FFI"]
```

## From source, with CMake

### FetchContent

```cmake
include(FetchContent)
FetchContent_Declare(VASDK
    GIT_REPOSITORY https://github.com/fatehmtd/VASDK.git
    GIT_TAG        v0.1.0)
set(VASDK_FLAVOR default)          # which providers: core, default or full (below)
FetchContent_MakeAvailable(VASDK)

target_link_libraries(my_app PRIVATE VASDK::VASDK VASDK::providers)   # the C++ API
# or
target_link_libraries(my_app PRIVATE VASDK::c)                         # the C library
vasdk_copy_runtime(my_app)                                             # Windows: vasdk_c.dll and its DLLs beside my_app
```

`add_subdirectory(third_party/VASDK)` does the same with a copy you vendor or keep as a git submodule. [CPM.cmake](https://github.com/cpm-cmake/CPM.cmake) works too: `CPMAddPackage("gh:fatehmtd/VASDK@0.1.0")`.

When VASDK is not the top-level project, it stays out of your way:

- **Build only:** it builds the libraries alone. No sample app, no test and no model download happen (`VASDK_BUILD_APPS`, `VASDK_BUILD_TESTS` and `VASDK_DOWNLOAD_MODELS` are off).
- **Your cache:** it never writes to your cache's `BUILD_SHARED_LIBS`.
- **Your targets:** it uses a target you already define (`spdlog::spdlog`, `nlohmann_json::nlohmann_json`, `hwy::hwy`) instead of fetching its own. ggml is the exception: VASDK's providers need [their own version](building.md#one-ggml), so configure stops when your project already has a `ggml` target and Phonon, LocalVQE, llama.cpp or whisper.cpp is on. Turn those off, or use an installed C library, which keeps its ggml inside.

### Targets

| Target | What |
| --- | --- |
| `VASDK::c` | The C library (shared): the C API and the providers built in |
| `VASDK::VASDK` | The C++ core (static by default; `VASDK_SHARED=ON` for shared, with a shared protobuf) |
| `VASDK::providers` | The provider catalog: every provider built, registered by config id (`va::thirdparty::registerAllProviders`) |
| `VASDK::<provider>` | One provider: `VASDK::silero_vad`, `VASDK::whistle_stt`, `VASDK::pocket_tts`, `VASDK::llamacpp`, … (the catalog target names without `vasdk_`) |

## Prebuilt, with find_package or pkg-config

An install prefix holds the C library, its headers and the files that find it:

```bash
cmake --preset release                    # the default flavor, no models, any x86_64 CPU
cmake --build --preset release
cmake --install build/release --prefix /opt/vasdk
```

```text
/opt/vasdk/
├── include/VASDK/c/vasdk.h, vasdk_providers.h, vasdk_c_export.h
├── include/VASDK/version.h
├── lib/libvasdk_c.so.0.1.0 (+ libonnxruntime.so.1, when a provider runs ONNX)
│   (Windows: bin/vasdk_c.dll, bin/onnxruntime.dll, lib/vasdk_c.lib)
├── lib/cmake/VASDK/VASDKConfig.cmake, VASDKConfigVersion.cmake, VASDKTargets.cmake
├── lib/pkgconfig/vasdk.pc
└── share/doc/vasdk/LICENSE, THIRD_PARTY_NOTICES.md, licenses/ (+ neutts/, when NeuTTS is built in)
```

```cmake
find_package(VASDK REQUIRED)                                       # -DCMAKE_PREFIX_PATH=/opt/vasdk
target_link_libraries(my_app PRIVATE VASDK::c)
vasdk_copy_runtime(my_app)                                         # Windows: vasdk_c.dll and its DLLs beside my_app

find_package(VASDK REQUIRED COMPONENTS silero_vad whistle_stt)     # fails if they aren't built in
message(STATUS "VASDK ${VASDK_VERSION}, C API ${VASDK_C_API_VERSION}, providers: ${VASDK_PROVIDERS}")
```

```bash
cc main.c $(pkg-config --cflags --libs vasdk)                      # PKG_CONFIG_PATH=/opt/vasdk/lib/pkgconfig
```

You can also skip the install: `-DVASDK_DIR=<VASDK's build directory>` points `find_package` straight at a build tree.

Each installed library has a fixed location:

- **Linux and macOS:** the library finds ONNX Runtime beside itself (rpath `$ORIGIN`, `@loader_path`).
- **Windows:** there is no rpath, so `vasdk_copy_runtime(<target>)` copies `vasdk_c.dll` and the DLLs it loads beside your program after each build. It works from source, from a build tree and from an install. Keeping `bin/` on `PATH` is not enough: Windows 11 ships an older `onnxruntime.dll` in System32, and Windows looks there before `PATH`, so the library would load that one.

`bin/` also holds `vasdk`, the command that downloads models ([Models](#models)).

On Windows, `bin/` also holds the DLLs `vasdk_c.dll` imports directly. For example, protobuf, abseil and curl, when they came from a package manager as DLLs. It doesn't hold the DLLs those load in turn (such as curl's zlib and OpenSSL). The release archives link protobuf and curl in (`VASDK_DEPENDENCY_SOURCE=FETCH`, `VASDK_FETCH_CURL=ON`), so of these they hold only OpenSSL's two.

A plain install leaves out two components; install them by name:

- **`apps`:** the sample apps, for example `cmake --install build --component apps`.
- **`vasdk_cpp_development`:** the static C++ libraries and headers. When the build's dependencies were installed packages, `find_package(VASDK COMPONENTS cpp)` also comes with them ([The C++ libraries from an install](#the-c-libraries-from-an-install)).

### A program

```c
#include <VASDK/c/vasdk.h>
#include <VASDK/c/vasdk_providers.h>

int main(void) {
    vasdk_providers* providers = vasdk_providers_create();
    vasdk_providers_add_all(providers);                 /* every provider built in */
    char* error = NULL;
    vasdk_session* session = vasdk_session_create("engine.txtpb", providers, /* ... */);
    /* ... */
}
```

The same from C++, through the header-only `vasdk.hpp` over the same library: handles that free themselves, `std::string`, `vasdk::Error` exceptions and `std::function` callbacks. It is the C API, so it keeps its stability. Build with C++17.

```cpp
#include <VASDK/c/vasdk.hpp>

int main() {
    vasdk::Registry registry;
    registry.addTool("create_booking", "Books a slot", [](std::string_view args) { return std::string(R"({"id": 42})"); });
    vasdk::Agent agent = vasdk::Agent::load("agent.txtpb", registry);
    vasdk::Providers providers = vasdk::Providers::builtIn();
    vasdk::Session session("engine.txtpb", providers, agent);
    session.onEvent([](std::string_view event) { /* a vasdk.engine.Event as JSON */ });
    session.start();
}
```

The [C API reference](reference/c-api.md) has the rest: agents, sessions, runtimes, models, and providers and processors written in C.

### The C++ libraries from an install

The C++ libraries are static. A program that links them also links their dependencies, so `find_package(VASDK COMPONENTS cpp)` finds those again in your program with `find_dependency`. That only works when they are installed packages. Build VASDK against installed dependencies, then install the component:

```bash
# The recipe's dependencies from Conan (conanfile.py); your distro's packages work the same way
conan install . -s compiler.cppstd=17 --build=missing
# conan_toolchain.cmake is in the generators folder Conan prints: build-conan/generators with Visual
# Studio, build-conan/Release/generators elsewhere
cmake -B build -DCMAKE_TOOLCHAIN_FILE=build-conan/generators/conan_toolchain.cmake -DVASDK_DEPENDENCY_SOURCE=AUTO
cmake --build build --config Release
cmake --install build --prefix /opt/vasdk                                         # the C library
cmake --install build --prefix /opt/vasdk --component vasdk_cpp_development       # the C++ libraries
```

`AUTO` uses an installed package wherever there is one; `SYSTEM` never downloads one of these packages. ctrack and the providers' own libraries (ggml, the cloud clients, miniaudio...) are downloaded either way. The install adds the C++ headers (`include/VASDK/`, the generated messages in `include/VASDK/proto/`, one folder per provider), the static libraries, and `lib/cmake/VASDK/VASDKCpp.cmake` with `VASDKCppTargets.cmake`:

```cmake
find_package(VASDK REQUIRED COMPONENTS cpp)        # the same toolchain file or CMAKE_PREFIX_PATH as VASDK's build
target_link_libraries(my_app PRIVATE VASDK::VASDK)                 # the core
target_link_libraries(my_app PRIVATE VASDK::providers)             # the catalog, when it is in the package
message(STATUS "C++ providers: ${VASDK_CPP_PROVIDERS}, catalog: ${VASDK_CPP_HAS_CATALOG}")

find_package(VASDK REQUIRED COMPONENTS cpp miniaudio_audio)        # with cpp, a provider is its C++ target
```

Some rules about this package:

- **What gets in.** At configure time, VASDK checks each C++ library's link interface. A library is in the package when everything it links is either another library of the package or a target an installed package defines: spdlog, nlohmann_json, protobuf, abseil, cpp-httplib, curl, OpenSSL, zlib, highway or ONNX Runtime. Otherwise it is left out, and so is whatever links it. The catalog links every provider, so one provider left out takes the catalog with it. The configure log names the package's contents and why each library was left out.
- **What stays out.** Any dependency the build downloads or compiles in itself:
  - with `VASDK_DEPENDENCY_SOURCE=FETCH` (the default), spdlog, protobuf and the rest, so no C++ package is made at all;
  - Microsoft's prebuilt ONNX Runtime (`onnxruntime_lib`);
  - a provider's own sources (Whistle's engine, sentencepiece, PFFFT, RNNoise, llama.cpp).

  Today that leaves the core, the catalog and the providers that need no such library (miniaudio, for example). For any other provider, add VASDK from source.
- **Not found.** Without the package, `find_package(VASDK COMPONENTS cpp)` fails and says why. The component still installs the libraries and headers, but nothing tells CMake how to link them.
- **Same build settings.** Build your program with the compiler, standard library, configuration and dependency versions VASDK was built with. The C++ API has no binary stability ([Versions](#versions-and-compatibility)).
- **Build tree.** `-DVASDK_DIR=<VASDK's build directory>` finds the same package without installing.

## Flavors

A flavor is a named set of providers. The release archives and packages each come in a flavor, and a source build picks one with `-DVASDK_FLAVOR=` ([`cmake/VASDKFlavors.cmake`](../cmake/VASDKFlavors.cmake)):

| Flavor | Providers | For |
| --- | --- | --- |
| `core` | None. The app adds its own with `vasdk_providers_add_*` | The smallest binary; your own backends |
| `default` | miniaudio, Silero VAD, energy/ZCR VAD, turn-1-mini, SmartTurn v3, Whistle STT, tinyasr, Pocket TTS, MiniLM, pyannote, LipSyncNet, HeadAudio, LocalVQE, RNNoise, VizAnim | On-device voice on every desktop platform, permissive licenses only |
| `full` | `default`, plus llama.cpp, whisper.cpp, Parakeet, Cohere Transcribe, Moonshine, Supertonic, MOSS-TTS, Phonon, NeuTTS, GLiNER, and the Deepgram, Cartesia, Fish Audio, Gradium and Gladia clients | Local LLM, larger models, and cloud STT and TTS |

Some rules about flavors:

- **Refining a flavor:** the `VASDK_BUILD_<NAME>` switches refine a flavor. For example, `-DVASDK_FLAVOR=default -DVASDK_BUILD_LLAMACPP=ON`.
- **Changing flavor:** a flavor applies to a fresh build directory, so a new flavor needs a new one.
- **No flavor:** each switch keeps its own default. On a desktop that is `default` without the energy VAD and with NeuTTS, whose license allows commercial use only under 1 million USD of yearly revenue. A project that adds VASDK from source gets it too, unless it sets `VASDK_FLAVOR` or `VASDK_BUILD_NEUTTS OFF`.
- **Phonon and NeuTTS are in `full` only:** Phonon's default checkpoint is CC BY-NC 4.0, and NeuTTS has the limit above ([THIRD_PARTY_NOTICES](../THIRD_PARTY_NOTICES.md)).

## Models

No package ships model files. They range from 0.3 MB to 3.1 GB and come under their own licenses. The model store fetches them when they're needed ([Models](models.md)):

```bash
vasdk models pull --config engine.txtpb     # what the config's providers load
vasdk models list                           # every model, its size, license and status
```

A config that names NeuTTS, as the sample apps' do, needs its license accepted: accept the terms on its [model page](https://huggingface.co/neuphonic/neutts-mini-1), set `HF_TOKEN` and add `--accept-license`. Without them `pull` still downloads the other models, and exits with an error.

The same from a program: `vasdk_models_pull` in C, `vasdk::Models` in C++, `vasdk.Models` in Python, `Models` in Kotlin. They download into the user's cache (`VASDK_MODELS_DIR` moves it), which is where a session looks when its config sets no `models_dir`. So pulling is the only setup.

- **Source build:** the build also downloads the enabled providers' models at configure time ([Building VASDK, Model files](building.md#model-files)).
- **Embedding project or package:** VASDK doesn't download models at build time (`VASDK_DOWNLOAD_MODELS` is off). Pull them with the model store, or give the session a models directory laid out the same way through `models_dir`.

## Options that matter to an integrator

| Option | Default | What |
| --- | --- | --- |
| `VASDK_FLAVOR` | empty | `core`, `default` or `full`: see [Flavors](#flavors) |
| `VASDK_BUILD_C_LIBRARY` | `ON` | The C library, `VASDK::c` |
| `VASDK_SHARED` | `OFF` | The C++ core as a shared library (needs a shared protobuf). The C library is then not built: the shared core exports the C API itself |
| `VASDK_DEPENDENCY_SOURCE` | `FETCH` | `FETCH` downloads pinned versions. `SYSTEM` uses `find_package` only (Conan, distro packages) for the [listed packages](building.md#dependencies), never a download. ctrack and the providers' own libraries (ggml, the cloud clients, miniaudio...) are downloaded either way. `AUTO` tries `find_package`, then downloads. `find_package(VASDK COMPONENTS cpp)` needs `SYSTEM`, or `AUTO` finding them |
| `VASDK_DOWNLOAD_MODELS` | on when top-level | Download models at configure time |
| `VASDK_DOWNLOAD_MODELS_MAX_MB` | empty | Skip the models larger than this |
| `VASDK_ENABLE_AVX2` | `ON` | AVX2 and FMA on x86_64 (GCC, Clang). `OFF` also keeps ggml from building for this machine's CPU, on any architecture. The release presets turn it off so the binary runs on any x86_64 CPU; the local LLM is slower for it |
| `VASDK_INSTALL` | `ON` | Generate the install rules, `find_package(VASDK)` and `vasdk.pc` |
| `VASDK_BUILD_APPS` | `OFF` | The sample apps ([apps](apps/README.md)) |

The presets in [`CMakePresets.json`](../CMakePresets.json) bundle these options:

| Preset | What |
| --- | --- |
| `dev` | Tests and apps |
| `apps` | The sample apps |
| `ci` | The `full` flavor, tests, apps and the Python binding |
| `release`, `release-core`, `release-full` | The packaged C library per flavor |
| `system-deps` | The [listed packages](building.md#dependencies) from `find_package` |

## Versions and compatibility

- **One version:** the repository's [`VERSION`](../VERSION) file sets the version of the SDK, the C library and every binding. A program reads it from `<VASDK/version.h>` (`VASDK_VERSION_STRING`, `VASDK_VERSION_NUMBER`) or at run time from `vasdk_version()`.
- **Below 1.0, a minor release may break the C API, the C++ wrapper `vasdk.hpp`, Python or Kotlin;** a patch release (0.1.1) may not. From 1.0, only a major release may ([C API, Stability](reference/c-api.md#stability)).
- **Asking for a version:** `find_package(VASDK 0.1)` accepts 0.1.x and refuses 0.2, even when 0.2 only adds to the C API. From 1.0, `find_package(VASDK 1.2)` will accept any later 1.x. Without a number, any version passes.
- **C API version:** `VASDK_C_API_VERSION` in `vasdk.h` is also the library's soname (`libvasdk_c.so.1`). It rises only when the C API breaks, so it isn't the major version.
- **No stability promise for the C++ API:** build it from the same source as your program, or link an install of it built with the same compiler, settings and dependency versions.
- **A program that loads the library at run time** (a plugin, a binding) compares `vasdk_c_api_version()` with the `VASDK_C_API_VERSION` it was built against: a different one is an incompatible library. The Python and Kotlin bindings do, and refuse it with an error.
- **Windows hosts with an older C++ runtime:** a process that loads its own older `msvcp140.dll` first (a JVM, a game engine) runs the library as well: it is built with `_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR`, which Visual Studio 17.10 and later need for that.

## Packages

Which channels publish VASDK, and their state:

| Channel | Gives | State |
| --- | --- | --- |
| CMake (`FetchContent`, `add_subdirectory`, CPM) | C++ API and C library from source | Available |
| `cmake --install`, `find_package`, pkg-config | The C library | Available |
| `cmake --install --component vasdk_cpp_development`, `find_package(VASDK COMPONENTS cpp)` | The C++ libraries, from a build against installed dependencies ([from an install](#the-c-libraries-from-an-install)) | Available |
| GitHub Releases | Archives per platform and flavor, checksums, SBOM, build provenance | From 0.1.0, the first release ([Release archives](#release-archives)) |
| Conan | The C library from source, dependencies from Conan | The recipe in the repository ([Conan](#conan)); Conan Center later |
| Homebrew | The C library | Planned |
| PyPI (`pip install vasdk`) | The Python binding with the C library inside | Planned: wheels made from the release archives ([what's left](releasing.md#python-and-kotlin)). Until then, [bindings/python](../bindings/python/README.md#a-wheel) builds a wheel locally |
| Maven Central (`com.vasdk:vasdk-android`, `com.vasdk:vasdk-jvm`) | The Kotlin binding with the C library inside | Planned ([what's left](releasing.md#python-and-kotlin)). Until then, [Android](apps/android.md#the-kotlin-binding-as-an-aar) builds the AAR locally and [bindings/kotlin](../bindings/kotlin/README.md) builds the JVM library |
| NuGet, npm, SwiftPM, crates.io, Go, pub.dev | Bindings over the C library | Later |

### Release archives

Each [release](https://github.com/fatehmtd/VASDK/releases), from 0.1.0, has one archive per platform and [flavor](#flavors): `vasdk-<flavor>-<version>-<platform>.tar.gz`, or `.zip` on Windows. Each unpacks to a folder of the same name holding an install prefix ([layout](#prebuilt-with-find_package-or-pkg-config)). No models are included; the [model store](models.md) fetches them.

| Platform | Built on | Needs |
| --- | --- | --- |
| `linux-x64`, `linux-arm64` | Ubuntu 24.04 | glibc 2.38, GCC 13's libstdc++ and the system's OpenSSL 3 (`libssl3`), as Ubuntu 24.04 has them; older distributions build from source until a manylinux_2_28 build lands |
| `macos-arm64`, `macos-x64` | macOS 15 | macOS 15 or later |
| `windows-x64` | Windows Server 2022, MSVC | The archive's `bin/` DLLs beside your program (`vasdk_copy_runtime`), and Microsoft's Visual C++ runtime |

Check an archive before you use it, then point CMake at it (here 0.1.0):

```bash
gh release download v0.1.0 --repo fatehmtd/VASDK -p 'vasdk-default-0.1.0-linux-x64.tar.gz' -p SHA256SUMS
sha256sum --check --ignore-missing SHA256SUMS
gh attestation verify vasdk-default-0.1.0-linux-x64.tar.gz --repo fatehmtd/VASDK   # built by this repository's release workflow
tar xzf vasdk-default-0.1.0-linux-x64.tar.gz
cmake -B build -DCMAKE_PREFIX_PATH=$PWD/vasdk-default-0.1.0-linux-x64             # then find_package(VASDK) as above
```

**Whistle's engine is included** in `default` and `full`: Cactus's prebuilt `libneedle3`, beside the C library, which finds it there. Keep the two together when you copy the library into your app. `vasdk models pull` fetches the model ([Whistle](providers/whistle.md#models-and-licenses)).

**Licenses:** `core` and `default` hold only libraries under permissive licenses, Whistle's engine among them (Apache 2.0, published without its source). `full` also holds NeuTTS's library, whose license allows commercial use only under 1 million USD of yearly revenue; on x86-64 that voice needs a CPU with AVX2, FMA and F16C ([NeuTTS](providers/neutts.md)).

**License texts:** after 0.1.0, an archive holds the text of every bundled library's license in `share/doc/vasdk/licenses/`, and NeuTTS's in `share/doc/vasdk/neutts/`. The build gathers them from the sources it compiles ([`cmake/VASDKLicenses.cmake`](../cmake/VASDKLicenses.cmake)). Most of these licenses ask that they go with every copy, so ship that folder with your app. For 0.1.0 they are files on the [release](https://github.com/fatehmtd/VASDK/releases/tag/v0.1.0): `THIRD-PARTY-LICENSES.txt` and `NEUTTS-LICENSES.txt`.

Each release also carries a CycloneDX SBOM. How releases are cut is covered in [Releasing VASDK](releasing.md).

### Conan

[`conanfile.py`](../conanfile.py) builds the C library from a checkout of this repository into your Conan cache. It takes spdlog, nlohmann_json, cpp-httplib, protobuf, libcurl and Highway from Conan:

```bash
conan create . -s compiler.cppstd=17 --build=missing                          # flavor default
conan create . -s compiler.cppstd=17 --build=missing -o "vasdk/*:flavor=full"  # or core
```

A project then requires `vasdk` and uses the package's own `find_package(VASDK)`, as with an archive:

```ini
# conanfile.txt
[requires]
vasdk/0.1.0

[generators]
CMakeToolchain
```

```cmake
find_package(VASDK REQUIRED)
target_link_libraries(app PRIVATE VASDK::c)
vasdk_copy_runtime(app)   # Windows: vasdk_c.dll and ONNX Runtime beside app
```

- **Needs C++17:** a profile that says `compiler.cppstd=14` (what `conan profile detect` writes for MSVC) gets `-s compiler.cppstd=17`.
- **Dependencies are hidden.** They are linked into `vasdk_c` statically and hidden, so a consumer links `VASDK::c` and nothing else.
- **Downloads at build time:**
  - ONNX Runtime: Microsoft's prebuilt shared library (the NuGet package `Microsoft.ML.OnnxRuntime`; the AAR on Android), pinned by SHA-256 and installed beside `vasdk_c`. Conan's own `onnxruntime` needs protobuf older than 7.
  - The sources a few providers compile in.

  This is why the recipe isn't on Conan Center yet: Conan Center builds offline.
- **No models:** the package holds none; the [model store](models.md) fetches them at run time.
- **Tested:** [`test_package/`](../test_package) builds and runs the programs of `tests/consumer/c_library` against the package. CI runs `conan create` on Linux and Windows.

## Platforms

| Platform | C library | Notes |
| --- | --- | --- |
| Windows x64 (MSVC) | Built by CI and the [release archives](#release-archives) | `vasdk_c.dll` exports only `VASDK_C_API` functions |
| Linux x64, arm64 | Built by CI and the [release archives](#release-archives) | Linker version script: only `vasdk_*` exported. What the archives need is [above](#release-archives) |
| macOS arm64, x64 | arm64 built by CI, both by the [release archives](#release-archives) | Exported symbols list: only `_vasdk_*` |
| Android arm64-v8a, x86_64 | Through Gradle ([Android](apps/android.md)); arm64-v8a built by CI | The AAR's `libVASDK.so`; moving it to `vasdk_c` comes with the Maven publication |
| iOS | Not supported | Needs an iOS build of the providers' dependencies (ONNX Runtime's iOS package) |
