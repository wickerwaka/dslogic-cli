# Repository Guidelines

## Project Structure

`cli/` contains the `dslogic-cli` tool. `libsigrok4DSL/` (device discovery, capture, hardware drivers) and `common/` (logging, minizip) are vendored from DSView. Runtime data lives in `res/` (firmware/bitstreams) and `demo/` (demo-device samples); keep code and capture files out of them. `DreamSourceLab.rules` holds the Linux udev rules.

## Build and Test

Dependencies: CMake 3.10+, pkg-config, glib-2.0, libusb-1.0, zlib.

```sh
cmake -S . -B build
cmake --build build
./build/dslogic-cli --demo -T 5 -o /tmp/demo.csv
```

Every change needs a clean build and a hardware-free demo capture (CSV, and `-f vcd` when output code changes); inspect the output.

The `--help` text (`usage()` in `cli/dslogic-cli.c`) is the tool's primary documentation and is aimed at agents as well as people: keep it accurate, under 80 columns, and copy it into the Usage section of `README.md` when it changes.

## Coding Style

C11 with GNU extensions. No formatter is configured: preserve the style of the file being edited. Vendored library code uses tabs; `cli/` uses four spaces. `snake_case` for functions, `UPPER_SNAKE_CASE` for macros and header guards.

## Commits

Short imperative summaries. Keep commits focused; don't commit build products, captures or local configuration. Call out changes to vendored `libsigrok4DSL/`, firmware or resources explicitly.
