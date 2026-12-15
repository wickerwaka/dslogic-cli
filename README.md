# dslogic-cli

`dslogic-cli` is a standalone, Qt-free command-line tool that captures logic
(digital) data from DreamSourceLab **DSLogic** devices and writes it to **CSV**
or **VCD**. It drives the high-level `ds_*` C API of `libsigrok4DSL`, the same
device library the [DSView](https://github.com/DreamSourceLab/DSView) GUI uses,
so it supports the same device/channel/trigger configuration without the GUI.

This repository was split out of DSView and keeps the history of the files it
contains. It carries only what the CLI needs:

| Path | Contents |
|------|----------|
| `cli/` | the `dslogic-cli` tool |
| `libsigrok4DSL/` | device discovery, capture and hardware drivers (from DSView) |
| `common/` | shared C utilities: logging, minizip (from DSView) |
| `res/` | DSLogic/DSCope firmware and FPGA bitstreams |
| `demo/` | sample data for the built-in demo device |
| `DreamSourceLab.rules` | Linux udev rules for USB access |

## Building

Dependencies: CMake 3.10+, a C compiler, pkg-config, `glib-2.0`,
`libusb-1.0` and zlib. On macOS: `brew install cmake pkg-config glib libusb`;
on Debian/Ubuntu: `apt install cmake pkg-config libglib2.0-dev libusb-1.0-0-dev zlib1g-dev`.

```sh
cmake -S . -B build
cmake --build build          # binary -> build/dslogic-cli
./build/dslogic-cli --demo -n 1k -o demo.csv   # hardware-free smoke test
cmake --install build        # installs bin/dslogic-cli and share/dslogic-cli/
```

On Linux the udev rules are installed too (disable with
`-DINSTALL_UDEV_RULES=OFF`), so the device is accessible without root;
reload them with `sudo udevadm control --reload` and replug the device.

## Usage

```
dslogic-cli [options]

  -C, --config FILE      read options from a config file (see below)
  -l, --list             list detected devices and exit
  -d, --device N         device index to use (default 0)
      --demo             use the built-in demo driver (no hardware)
  -c, --channels SPEC    channels to enable, e.g. 0,1,2-7 (default: all)
      --name SPEC        name channels, e.g. "0=SCL,1=SDA,5=UART/TX"
                         (repeatable; names may contain '/' and '#')
  -r, --samplerate RATE  sample rate, e.g. 1M, 16M, 100k (default: device)
  -n, --samples N        number of samples to capture, e.g. 1M
      --threshold VOLTS  input threshold voltage (DSLogic VTH)
  -t, --trigger SPEC     simple trigger, e.g. "ch0=R,ch3=1" or by name "SCL=R"
      --trigger-pos PCT  pre-trigger position percent 0-100 (default 0)
  -T, --timeout SEC      max seconds to wait for capture (default 30; 0=forever)
  -f, --format FMT       output format: csv or vcd (default csv)
  -o, --output FILE      output file ('-' = stdout, the default)
      --res-dir PATH     resource base dir (contains res/ and demo/)
  -v, --verbose          print progress to stderr
  -h, --help             show this help
```

### Channel names (`--name`)

`--name` takes comma-separated `IDX=NAME` entries (the `ch` prefix on the index
is allowed, e.g. `ch5=UART`). It is repeatable, and later entries override
earlier ones. Names may contain `/` and `#` (anything except `,`, which
separates entries, and a newline). The names are applied to the device, used as
the CSV/VCD column headers, and can be referenced in `--trigger`.

```sh
dslogic-cli -c 0-7 --name "0=SCL,1=SDA,5=UART/TX" --name "6=IRQ#" ...
```

### Trigger conditions (`--trigger`)

Comma-separated `chK=COND` clauses (the `ch` prefix is optional, so `3=R` also
works). Channels not named default to don't-care.

| COND | meaning      |
|------|--------------|
| `R`  | rising edge  |
| `F`  | falling edge |
| `1`  | level high   |
| `0`  | level low    |
| `E`  | either edge  |
| `X`  | don't care   |

A clause key may be a **channel name** (matched first, exactly) or a numeric
index (with an optional `ch` prefix), so `--trigger "SCL=R,3=1"` works once `SCL`
has been named. This is the **simple** (single-stage) trigger, matching the
GUI's per-channel trigger. `--trigger-pos` sets the pre-trigger capture position
(percent). If a trigger is armed but never fires, the capture waits until
`--timeout` and then stops (with however many samples arrived).

## Config file (`--config`)

Every option can be supplied from a config file instead of the command line.
The format is one `key = value` per line, where `key` is a long option name
(without `--`). Lines whose first non-blank character is `#` or `;` are
comments; a `#` inside a value (after `=`) is kept, so channel names may contain
`#`. The `name` key may appear multiple times. **Command-line options override
the config file**, so a config can hold your defaults while you tweak one thing
on the CLI.

```ini
# capture.conf — DSLogic I2C+UART sniff
demo        = true          ; flags accept true/false/yes/no/on/off
channels    = 0-7
samplerate  = 1M
trigger     = SCL=R, SDA=1   # trigger by channel name
trigger-pos = 25
format      = vcd
output      = cap.vcd

# channel names ('/' and '#' are fine inside values)
name = 0=SCL
name = 1=SDA
name = 5=UART/TX
name = 6=IRQ#
```

```sh
dslogic-cli --config capture.conf            # run entirely from the file
dslogic-cli --config capture.conf -o run2.vcd   # override just the output
```

### Examples

```sh
# List devices
dslogic-cli --list

# Capture 1M samples on D0..D7 at 16 MHz to CSV
dslogic-cli -d 0 -c 0-7 -r 16M -n 1M -f csv -o cap.csv

# Name channels and trigger by name: rising SCL while SDA high, 10% pre-trigger
dslogic-cli -c 0-7 -r 16M -n 1M --name "0=SCL,1=SDA" \
            -t "SCL=R,SDA=1" --trigger-pos 10 -f vcd -o cap.vcd

# Smoke-test without hardware using the demo driver
dslogic-cli --demo -c 0-7 -r 1M -f csv -o demo.csv
```

## Resource directory

DSLogic devices need firmware/bitstream files (`<base>/res/*.fw`, `*.bin`) and
the demo driver reads sample files from `<base>/demo/`. The `--res-dir` option
(or `$DSLOGIC_CLI_RES_DIR`, or the legacy `$DSVIEW_RES_DIR`) points at this
**base** directory. Resolution order: `--res-dir` → `$DSLOGIC_CLI_RES_DIR` →
`$DSVIEW_RES_DIR` → installed `<prefix>/share/dslogic-cli` → the source tree.
Run with `-v` to see the resolved paths.

## Output formats

- **CSV**: a `; samplerate=...` comment, a header row of channel names, then one
  row of `0`/`1` per sample per channel.
- **VCD**: standard value-change dump with a `$timescale` of one sample period
  (in ps); openable in gtkwave etc.

Channel names are emitted verbatim as headers. Avoid `,` in names (it breaks the
CSV column split) and whitespace (VCD signal references are whitespace-delimited);
`/` and `#` are fine in both, though some VCD viewers treat `/` as a scope
separator.

## Notes & limitations

- **Logic mode only.** DSO/analog capture and protocol decoding are out of scope.
- **Demo channel selection.** The demo driver replays a fixed sample file and
  does not truly extract a channel subset, so with `--demo` a `-c` subset may not
  line up label-to-content. Real DSLogic hardware packs exactly the enabled
  channels (ascending index order), which is what the column mapping assumes.
- **Sample depth rounding.** Hardware rounds `--samples` up to its internal block
  size (e.g. 64000 → 64512).
- Fixed-depth buffered capture only; continuous/streaming and multi-stage
  (advanced/serial) triggers are not yet implemented.

## How it works

The data path mirrors the DSView GUI (`DSView/pv/sigsession.cpp` upstream):

1. `ds_lib_init`, set firmware/user dirs, register datafeed + event callbacks.
2. `ds_get_device_list` / `ds_active_device`; verify `LOGIC` mode.
3. Enable channels (`ds_enable_device_channel_index`); set `SR_CONF_SAMPLERATE`,
   `SR_CONF_LIMIT_SAMPLES`, `SR_CONF_VTH`.
4. Configure the trigger via `ds_trigger_*` (`trigger_parse.c`).
5. `ds_start_collect`; buffer `SR_DF_LOGIC` payloads (LA_CROSS_DATA) until
   `DS_EV_COLLECT_TASK_END`.
6. De-interleave the channel-interleaved 64-bit-word stream and write CSV/VCD.

## License

GPL-2.0-or-later; see `COPYING`. `libsigrok4DSL` and `common/` come from
DSView and keep their original copyright notices.
