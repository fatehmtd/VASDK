# Releasing VASDK

*How a version of VASDK is cut and published, for maintainers. The workflows are [`.github/workflows/`](../.github/workflows/); the version is [`VERSION`](../VERSION); what a consumer gets is [Using VASDK in your project](integrating.md).*

## The version

[`VERSION`](../VERSION) holds the one version, `MAJOR.MINOR.PATCH` ([Semantic Versioning](https://semver.org)):

- **CMake:** both projects and Android's (`project(... VERSION ${VASDK_VERSION})`), `<VASDK/version.h>` and `vasdk_version()` read it.
- **Library:** the C library's file version follows it (`libvasdk_c.so.0.1.0`). Its soname doesn't: that is the C API version, below.
- **Bindings:** the Kotlin JVM library reads it. The Python binding states it in `pyproject.toml`; `cmake/check_versions.py --set` writes both. The Android AAR has no version yet.
- **Check:** `ctest` (`vasdk_versions`, [`cmake/check_versions.py`](../cmake/check_versions.py)) fails when any of them disagrees.

Nobody edits it by hand: a release raises it from the [Conventional Commits](https://www.conventionalcommits.org) since the last release ([`cmake/next_version.py`](../cmake/next_version.py)). So the commit subject, or the pull request title of a squash merge, says what changed:

| Change | Commit | Below 1.0 | From 1.0 |
| --- | --- | --- | --- |
| A fix, docs, build, a refactor | `fix(tts): …`, `docs: …`, anything else | `PATCH`: 0.1.0 to 0.1.1 | `PATCH` |
| Something new: a C function, a provider, an option, a field | `feat(engine): …` | `MINOR`: 0.1.0 to 0.2.0 | `MINOR` |
| A break in the C API, `vasdk.hpp`, Python or Kotlin: a function or method changed or removed, a type's layout changed | `feat!: …`, or a `BREAKING CHANGE:` footer | `MINOR`: 0.1.0 to 0.2.0 | `MAJOR` |

The highest one since the last release wins.

- **The first release** is 0.1.0: before any `v*` tag, the version is `VERSION` as it is.
- **1.0.0 never comes from the commits.** A maintainer asks for it, with the bump `major`.
- **The C API version** (`VASDK_C_API_VERSION`, the soname) is raised by hand, in the commit that breaks the C API and in the bindings with it. A break in `vasdk.hpp`, Python or Kotlin alone doesn't raise it ([C API, Stability](reference/c-api.md#stability)).
- **The C++ API** built from source has no compatibility promise: a change there alone is `feat`, not breaking.
- **A `VERSION` raised by hand** above the computed one wins.

### When 1.0

1.0.0 promises that the C API, `vasdk.hpp`, Python and Kotlin only break in a major release. It is time for it when:

- several 0.x releases in a row didn't break the C API;
- the Python and Kotlin packages are on PyPI and Maven Central;
- at least one project outside this repository is built on it.

## Cutting a release

A release only happens when a maintainer starts one: nothing runs on a merge.

```mermaid
flowchart LR
    A["Actions > Release ><br/>Run workflow on master<br/>(publish, bump)"] --> B["version<br/>next_version.py: the last<br/>v* tag + commits since"]
    B --> C["archives<br/>per platform x flavor,<br/>with that version"]
    C -->|publish| D["commit 'chore: release X.Y.Z'<br/>to master, tag vX.Y.Z"]
    D --> E["GitHub release<br/>SHA256SUMS, SBOM, provenance"]
    E --> F["packages<br/>Conan, Homebrew,<br/>PyPI, Maven Central"]
```

1. **Start it.** GitHub, Actions, **Release**, Run workflow, on `master` ([`release.yml`](../.github/workflows/release.yml)). From the command line: `gh workflow run release.yml -f publish=true`.
   - **publish** unticked is a dry run: it builds every archive with the next version and keeps them as the run's artifacts, publishing nothing. Do one before a release whose build changed.
   - **bump** is `auto` (from the commits), or `patch`, `minor` or `major` to force it. `major` is how 0.x becomes 1.0.0.
   - The run's summary says the version and why ("minor from 12 commits since v0.1.0: 0 breaking, 3 feat, 9 other").
2. **The archives.** Each platform and flavor is built with the `release` presets and installed. Each archive is `vasdk-<flavor>-<version>-<platform>.tar.gz` (`.zip` on Windows), holding the install prefix ([layout](integrating.md#prebuilt-with-find_package-or-pkg-config)).
3. **Publication,** with publish ticked, once every archive is built (all three flavors):
   - **The version commit:** `chore: release X.Y.Z` on `master`, raising `VERSION` and `pyproject.toml`, so the tag holds the version it releases. It's pushed only as a fast-forward: if `master` moved while the archives were built, the run stops before tagging, and you run it again. The first release has `VERSION` right already, and adds no commit.
   - **The tag** `vX.Y.Z` on that commit.
   - **The GitHub release:** the archives, `SHA256SUMS`, a CycloneDX SBOM and [build provenance](https://docs.github.com/actions/security-for-github-actions/using-artifact-attestations) (`gh attestation verify <file> --repo fatehmtd/VASDK`), with notes GitHub writes from the merged pull requests.
4. **The packages:** see [Channels](#channels).

| Platform | Runner | Note |
| --- | --- | --- |
| `linux-x64`, `linux-arm64` | Ubuntu 24.04 | Needs the system's OpenSSL (libssl 3), glibc 2.38 and GCC 13's libstdc++. A manylinux_2_28 container comes next, for older distributions |
| `macos-arm64`, `macos-x64` | macOS 15 (Apple silicon, Intel) | The runner's Homebrew OpenSSL is linked in (`OPENSSL_USE_STATIC_LIBS`), as macOS has none of its own. The job fails if a library in the archive loads anything but the system's libraries and the archive's own |
| `windows-x64` | Windows Server 2022, MSVC | curl over Schannel. The remote control's HTTPS uses the runner's OpenSSL, whose two DLLs ship beside `vasdk_c.dll` |

Every archive is required, the `full` flavor's too: a release publishes only when all 15 built.

Each job downloads a small model with the archive's own `vasdk` command, so an archive whose HTTPS doesn't work fails too. Whistle's engine ships beside the C library in `default` and `full`, and the job fails without it ([Release archives](integrating.md#release-archives)).

## Channels

| Channel | Built from | Credentials | State |
| --- | --- | --- | --- |
| GitHub release | `release.yml` | `GITHUB_TOKEN` | Ready; the first release is 0.1.0 |
| Conan | [`conanfile.py`](../conanfile.py) in the repository, built by CI | None | Ready ([Conan](integrating.md#conan)) |
| Conan Center | The same recipe, in a pull request to conan-center-index | None | Planned: Conan Center builds offline, so ONNX Runtime and the providers' sources must come from Conan first |
| Homebrew | A formula in a tap, from the source archive | A tap repository | Planned |
| PyPI | Wheels repackaged from the release archives, with the C library inside | Trusted publishing (OIDC), no token | Planned ([what's left](#python-and-kotlin)) |
| Maven Central | `com.vasdk:vasdk-android`, `com.vasdk:vasdk-jvm` | The `com.vasdk` namespace (registered and verified on the Central Portal) and a signing key | Planned ([what's left](#python-and-kotlin)) |

Each channel's page goes into [Using VASDK in your project, Packages](integrating.md#packages) as it ships.

## Python and Kotlin

The bindings aren't published yet; a release ships without them, and adding them later is a `feat` (a `MINOR` release). The Python wheel and the Kotlin JVM library already take their version from `VERSION`; the Android AAR doesn't yet. What's left:

**PyPI (`vasdk`):**

1. **Wheels in `release.yml`:** a job after `archive` that unpacks each platform's `default` archive (so the wheel speaks with PocketTTS, and holds no NeuTTS), runs [`bundle.py`](../bindings/python/bundle.py) on its `lib/` (or `bin/` on Windows), and builds the wheel. [`setup.py`](../bindings/python/setup.py) already tags it `py3-none-<platform>`, since it carries a native library and no extension. The generated messages aren't in the archives, so the job passes them with `VASDK_PYTHON_PROTOS`.
2. **Linux tags:** PyPI rejects `linux_x86_64`, so `auditwheel repair` retags the wheel. On the Ubuntu 24.04 build that is a tag for glibc 2.38 or newer, which only recent distributions install; the manylinux_2_28 container ([Cutting a release](#cutting-a-release)) widens it.
3. **Trusted publisher:** register it once on pypi.org (a pending publisher for the project `vasdk`, the workflow `release.yml`, an environment such as `pypi`). The job then needs `id-token: write` and `pypa/gh-action-pypi-publish`, and no token.
4. **A test of the wheel:** install it into a clean environment and run [`bindings/python/tests`](../bindings/python/tests) against it, before publishing.

**Maven Central (`com.vasdk`):**

1. **The namespace:** done. `com.vasdk` is registered and verified on the Sonatype Central Portal.
2. **Credentials:** a GPG signing key (its public half on a keyserver such as keys.openpgp.org) and a Central Portal user token, kept as repository secrets.
3. **`vasdk-jvm`:** [`bindings/kotlin/build.gradle.kts`](../bindings/kotlin/build.gradle.kts) adds `maven-publish` and `signing` (or a plugin that does both for Central), sources and Javadoc jars, and the C library per platform from the archives, in the folders JNA looks in (`darwin-aarch64/`, `darwin-x86-64/`, `linux-x86-64/`, `linux-aarch64/`, `win32-x86-64/`).
4. **`vasdk-android`:** the AAR still carries `libVASDK.so`; it moves to `vasdk_c` first ([Platforms](integrating.md#platforms)). It also needs its version read from `VERSION` ([`build.gradle`](../VASDK_ANDROID/vasdk/build.gradle) sets none). Then it publishes the same way.
5. **A job in `release.yml`** that runs after the GitHub release and publishes both.

## Checklist

- **CI passes on `master`:** every platform, the exports check and the subproject build.
- **Licenses recorded:** `THIRD_PARTY_NOTICES.md` and "Sources and licenses" in the [provider catalog](provider-catalog.md) list every new library and model, since the archives ship the notices. The license texts are gathered by the build, which stops when a downloaded library has none (`cmake/VASDKLicenses.cmake`).
- **The dry run is green,** and its summary's version is right for what changed (table above). Otherwise run with a forced bump.
- **After the release:** it lists all archives, `SHA256SUMS` matches them, and its notes read well (GitHub lists the merged pull requests; add words where they need them).
