# Repository Guidelines

## Project Structure

`cli/` contains the `dsl-capture` tool. `libsigrok4DSL/` (device discovery, capture, hardware drivers) and `common/` (logging, minizip) are vendored from DSView. Runtime data lives in `res/` (firmware/bitstreams) and `demo/` (demo-device samples); keep code and capture files out of them. `DreamSourceLab.rules` holds the Linux udev rules.

## Build and Test

Dependencies: CMake 3.10+, pkg-config, glib-2.0, libusb-1.0, zlib.

```sh
cmake -S . -B build
cmake --build build
./build/dsl-capture --demo -n 1k -T 5 -o /tmp/demo.csv
```

Every change needs a clean build and a hardware-free demo capture (CSV, and `-f vcd` when output code changes); inspect the output.

## Coding Style

C11 with GNU extensions. No formatter is configured: preserve the style of the file being edited. Vendored library code uses tabs; `cli/` uses four spaces. `snake_case` for functions, `UPPER_SNAKE_CASE` for macros and header guards.

## Commits

Short imperative summaries. Keep commits focused; don't commit build products, captures or local configuration. Call out changes to vendored `libsigrok4DSL/`, firmware or resources explicitly.
