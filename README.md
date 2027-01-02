<p align="center">
  <img src="assets/banner.jpg" alt="Sashfold — open-source web browser" width="720">
</p>

# Sashfold

[![CI](https://github.com/codingncaffeine/Sashfold/actions/workflows/ci.yml/badge.svg)](https://github.com/codingncaffeine/Sashfold/actions/workflows/ci.yml)

**A web browser written from scratch, for Windows, Linux, and macOS.** It is early, it is public, and it measures itself on public yardsticks, never vibes.

## The bar, and the pledge

**The bar.** Every feature is to be at least what the shipping browsers offer, and better where it can be. Where Sashfold is short of that today, it is because the work is not done — never because it was decided against.

**The pledge.** Whatever can be written from scratch is: the code that ships in a Sashfold binary is written in this repository, and the binary links only the operating system's interfaces and the language runtime, which [`tools/pledge-check.sh`](tools/pledge-check.sh) enforces in CI. Where a thing cannot be written here — a graphics card's driver, the operating system's own TLS on Windows and macOS — Sashfold uses what the platform provides, as every browser does. The pledge is how Sashfold is built; it is never a reason for a feature to fall short of the bar.

No telemetry, no sponsored tiles, no default-search auction, no account, no cloud AI. The boundary, drawn exactly: [The Pledge](https://github.com/codingncaffeine/Sashfold/wiki/The-Pledge).

## What works today

- Browsing the live web over HTTPS — its own TLS on Linux, SChannel on Windows ([Networking](https://github.com/codingncaffeine/Sashfold/wiki/Networking)).
- The complete WHATWG HTML parser ([Parsing](https://github.com/codingncaffeine/Sashfold/wiki/Parsing)).
- CSS — the cascade, flexbox, grid, tables, `@font-face` ([Styling](https://github.com/codingncaffeine/Sashfold/wiki/Styling), [Layout](https://github.com/codingncaffeine/Sashfold/wiki/Layout)).
- Its own text rasterizer and image decoders ([Painting and text](https://github.com/codingncaffeine/Sashfold/wiki/Painting-and-text)).
- On Linux the GPU draws the pages and puts the window together from layers, through Vulkan with shaders Sashfold's own code writes, so a scroll repaints nothing; a machine with no usable GPU is drawn in software. Windows can do the same (`SASHFOLD_GPU=1`; it has not been tried on many machines yet).
- WebGL 1 and 2, with a shading language compiler of its own.
- A JavaScript engine with the DOM, events, timers, modules and promises, and a WebAssembly engine beside it ([Scripting](https://github.com/codingncaffeine/Sashfold/wiki/Scripting)).
- A shell — tabs, private tabs, bookmarks, history, a download manager with pause and resume, address-bar suggestions, zoom, containers, themes, a settings page, site information with per-site permissions and data, an HTTPS-everywhere mode, dark pages that follow the desktop, devtools, reader mode ([The shell](https://github.com/codingncaffeine/Sashfold/wiki/The-shell)).

What is still short of the bar is listed, not hidden: [Not written yet](https://github.com/codingncaffeine/Sashfold/wiki/Not-written-yet). The design is on the wiki too: [Architecture](https://github.com/codingncaffeine/Sashfold/wiki/Architecture), [Why C++](https://github.com/codingncaffeine/Sashfold/wiki/Why-C%2B%2B), [Security defaults](https://github.com/codingncaffeine/Sashfold/wiki/Security-defaults).

## Measured

| Yardstick | Score |
|---|---|
| html5lib tokenizer / tree construction | **7032 / 7032** and **1784 / 1784** (100%) |
| WPT URL parsing | **893 / 893** (100%) |
| Unicode bidi | **91,707 / 91,707** and **770,241 / 770,241** (100%) |
| Unicode line breaking | **16,672 / 16,672** (100%) |
| WPT reference and crash tests | **19659 / 24864 (79.1%)** — [sashfold.com/wpt.html](https://sashfold.com/wpt.html) |
| Khronos WebGL conformance, 1.0 / 2.0 (pages) | **871 / 887** and **1119 / 1184** (98.2% and 94.5%) |
| WPT testharness tests | **444721 / 501038 (88.8%)** — [sashfold.com/wpt-harness.html](https://sashfold.com/wpt-harness.html) |
| WPT accessibility API tests, over AT-SPI2 | **688 / 752 (91.5%)** |
| test262 | **42455 / 45860 (92.6%)** — [sashfold.com/test262.html](https://sashfold.com/test262.html) |
| WebAssembly spec suite | **66322 / 66330 (99.99%)** |
| The Sashfold 100 | [sashfold.com/sashfold100](https://sashfold.com/sashfold100/) · [the Linux render](https://sashfold.com/sashfold100/linux/) |

Most of these scores are enforced in CI, where a test that stops passing fails the build. The two exceptions, the scripted WPT tests and the WebGL conformance pages, are run locally before a change that touches them is pushed. How each is scored is on [Measurements](https://github.com/codingncaffeine/Sashfold/wiki/Measurements).

## Building

Requires CMake ≥ 3.24, Ninja, and a C++23 compiler (gcc ≥ 13 or clang ≥ 16). Nothing else.

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

The compilers and tools by distribution:

```
sudo pacman -S --needed base-devel cmake ninja                      # Arch
sudo apt install build-essential cmake ninja-build                  # Debian 13 / Ubuntu 24.04 or later (gcc ≥ 13)
sudo apk add build-base cmake ninja linux-headers                   # Alpine (musl)
```

On musl the same steps build and run it; CI builds and tests every change on Alpine.

`bash tools/buildall.sh` runs the gcc and clang lanes plus the pledge and egress checks.

Configure with `-DSASHFOLD_DEV_BIN=ON` and every build also puts the browser at `bin/sashfold`, ready to run from the top of the tree.

## Running

Downloads are on the [releases page](https://github.com/codingncaffeine/Sashfold/releases): a Windows x64 zip, a Linux x64 tarball and a Debian package, or `sashfold-bin` on the AUR.

```
sashfold                                    # the browser window (Windows and Linux)
sashfold https://example.org/               # ...opened on a page
sashfold --render page.html -o out.png      # render a page headlessly
sashfold --bench page.html                  # time parse, style, layout, paint
sashfold --script tests/shell/live.script   # drive the shell from a text file
```

Every mode and flag is on [Running Sashfold](https://github.com/codingncaffeine/Sashfold/wiki/Running-Sashfold); the window's look comes from a theme file ([Themes](https://github.com/codingncaffeine/Sashfold/wiki/Themes)).

## License

[BSD-2-Clause](LICENSE).

`src/net/PublicSuffixData.cpp` is generated from the
[Public Suffix List](https://publicsuffix.org/) and is available under the
[Mozilla Public License 2.0](https://mozilla.org/MPL/2.0/).
