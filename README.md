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
./build/dslogic-cli --demo -o demo.csv          # hardware-free smoke test
cmake --install build        # installs bin/dslogic-cli and share/dslogic-cli/
```

On Linux the udev rules are installed too (disable with
`-DINSTALL_UDEV_RULES=OFF`), so the device is accessible without root;
reload them with `sudo udevadm control --reload` and replug the device.

## Usage

The `--help` output is the full reference, written so a person or an agent can
use the tool without other documentation:

```
Usage: dslogic-cli [options]

Capture digital logic from a DreamSourceLab DSLogic analyzer over USB and
write it as CSV or VCD. Each run does one capture: configure, wait for the
trigger (if any), record N samples, write the file, exit. Data goes to
--output (stdout by default); messages and errors go to stderr.

EXIT STATUS
  0    capture completed and was written
  1    error (bad option, no device, unsupported setting, I/O); see stderr.
       No output is written, except a partial file on a write error.
  2    --timeout expired first (e.g. trigger never fired); what was recorded,
       possibly no samples, was still written
  130  interrupted by Ctrl-C/SIGTERM; what was recorded was still written

DEVICE SELECTION
  -l, --list             list connected DSLogic devices, one per line as
                         "[N] MODEL" (e.g. "[0] DSLogic U3Pro16"), and exit
  -d, --device N         use device N (0-based index from --list; default 0).
                         Indexes follow USB detection order, so with several
                         devices check --list rather than assuming.
      --rates            print the selected device's channel count and valid
                         samplerates, and exit (combine with -d or --demo)
      --demo             use the built-in demo device instead of hardware (see
                         DEMO DEVICE); it is never used or listed otherwise

CAPTURE SETTINGS
  Every run starts from the hardware defaults, not from the previous run:
  -r 1M, -n 1M (1 s), --threshold 1.0. Set what matters to you explicitly.

  -c, --channels SPEC    channels to record: 0-based indexes and ranges, e.g.
                         0,1,4-7 (default: all; DSLogic has 16, U3Pro32 has 32)
      --name SPEC        name channels: IDX=NAME[,IDX=NAME...], e.g.
                         "0=SCL,1=SDA". Repeatable; a later name for the same
                         index wins. Names become the CSV/VCD column headers
                         and can be used in --trigger. No ',' or spaces in
                         names; '/', '#', '-' and '_' are fine. A channel
                         without a name is called by its bare index, e.g. 3.
  -r, --samplerate RATE  samples per second; suffix k, M or G (any case,
                         optionally followed by Hz), e.g. 1M, 10MHz. Sample
                         at 4-10x the fastest signal frequency (e.g. 10M-20M
                         for a 2 MHz clock, 1M-2M for 115200 baud UART), and
                         fast enough that the shortest pulse spans several
                         samples. Valid rates depend on the model and USB
                         speed, not on -c: typically
                         50k 100k 200k 400k 500k 1M 2M 4M 5M 10M 20M
                         (U3Pro32 on USB 3: 100k-10M). Run --rates for the
                         exact list. A rate not offered exits with status 1
                         and an error listing the valid ones.
  -n, --samples N        total samples per channel, including the pre-trigger
                         part; suffix k, M or G (x1e3, x1e6, x1e9; any case),
                         e.g. 1M. Duration = N / RATE (1M at 10M = 0.1 s).
                         Hardware may round N up to its block size, so the
                         output can have slightly more samples than asked.
      --threshold VOLTS  input threshold in volts for all channels: above it
                         reads 1. Use about half the logic supply, e.g. 1.6
                         for 3.3 V logic, 0.9 for 1.8 V, 2.5 for 5 V.

TRIGGER
  -t, --trigger SPEC     start recording when a condition is met. SPEC is a
                         comma-separated list of CHANNEL=COND, where CHANNEL is
                         an index (0, 7, or ch7) or a --name'd channel (exact,
                         case-sensitive). All clauses must hold at once (AND).
                         COND: R rising edge, F falling edge, 1 high, 0 low,
                               E either edge, X don't care.
                         Normally use one edge clause plus any level clauses:
                         it fires on the sample where the edge occurs while
                         every level clause holds.
                         Example: -t "3=F" or -t "CS#=F,CLK=1".
                         Without --trigger, recording starts immediately.
      --trigger-pos PCT  percent of the N samples recorded before the trigger,
                         0-100 (default 0). The trigger sample is at index
                         about N*PCT/100, e.g. -n 1M --trigger-pos 25 puts it
                         near sample 250000 (CSV line 250003).
  -T, --timeout SEC      stop after SEC seconds (default 30; 0 = never) and
                         exit with status 2. The clock starts when the capture
                         starts and covers the wait for the trigger plus the
                         recording (N / RATE), so allow for both; for a rare
                         event use -T 0 or a limit well beyond the wait.

OUTPUT
  -f, --format FMT       csv (default) or vcd. Not inferred from the filename.
  -o, --output FILE      output path, or '-' for stdout (default)

  CSV: line 1 is "; samplerate=HZ", line 2 is a header of channel names
  (a channel without a name is shown by its index), then one line per sample
  with a 0/1 column per recorded channel in ascending index order. Sample k
  is on line k+3, at time k / samplerate seconds. A file with only the two
  header lines recorded no samples. Example:
      ; samplerate=10000000
      SCL,SDA
      1,1
      1,0
  VCD: standard value change dump (for GTKWave, PulseView, sigrok, etc.).
  $timescale is one sample period (e.g. 100000 ps at 10M), so timestamp #k
  is sample k; signals are named after the channels.
  Files written after a timeout or Ctrl-C are complete and well formed.

CONFIG FILE
  -C, --config FILE      read options from FILE, then apply the command line
                         on top (command-line options win; a command-line
                         --name replaces the file's name for that index only).
                         FILE has one "key = value" per line; keys are the
                         long option names without '--'.
                         The value is everything after the first '=', trimmed,
                         unquoted (so "name = 4=CS#" and "trigger = CS#=F"
                         work). Switches (demo, list, rates, verbose) take
                         true/false. A line starting with '#' or ';', or text
                         after " #" or " ;", is a comment.
                         Example:
                             channels   = 4-7
                             name       = 4=CS#
                             name       = 5=CLK
                             samplerate = 20M   # 10x the SPI clock
                             trigger    = CS#=F
                             timeout    = 0
                             format     = vcd
                             output     = spi.vcd

OTHER
      --res-dir PATH     directory containing res/ (device firmware) and demo/.
                         Found automatically for installed and in-tree
                         builds; needed only if those files were moved. Also
                         settable with $DSLOGIC_CLI_RES_DIR.
  -v, --verbose          print progress and driver messages to stderr
  -h, --help             show this help

DEMO DEVICE (--demo)
  For trying the tool and testing parsers without hardware. It replays a fixed
  16-channel recording: always 131072 samples at 25 MHz, whatever -n or -c
  say (-c only picks the columns). Channels 0, 1, 5, 9, 12-15 are pre-named
  SDA, SCL, UART, CAN-FD, CLK, CS#, MOSI, MISO; --name overrides them. Omit
  -r or use -r 25M (other rates exit with status 1); --threshold and
  --trigger have no effect.

EXAMPLES
  dslogic-cli --list
  dslogic-cli -d 1 --rates
  dslogic-cli -c 0-7 -r 10M -n 1M --threshold 1.6 -o capture.csv
  dslogic-cli -c 0,1 --name "0=SCL,1=SDA" -r 4M -n 2M -t "SDA=F,SCL=1" \
              --trigger-pos 10 -T 60 -f vcd -o i2c.vcd
  dslogic-cli --demo -c 0-3 -o - | head
```

## Resource directory

DSLogic devices need firmware/bitstream files (`<base>/res/*.fw`, `*.bin`) and
the demo driver reads sample files from `<base>/demo/`. The `--res-dir` option
(or `$DSLOGIC_CLI_RES_DIR`, or the legacy `$DSVIEW_RES_DIR`) points at this
**base** directory. Resolution order: `--res-dir` → `$DSLOGIC_CLI_RES_DIR` →
`$DSVIEW_RES_DIR` → installed `<prefix>/share/dslogic-cli` → the source tree.
Run with `-v` to see the resolved paths.

## Notes & limitations

- **Logic mode only.** DSO/analog capture and protocol decoding are out of scope.
- **Default channel mode only.** The tool leaves the device in the driver's
  default streaming channel mode, which caps the rate at 20 MHz with 16
  channels on most models (10 MHz with 32 channels on a U3Pro32 over USB 3).
  The faster buffered modes (100 MHz-1 GHz on fewer channels) are not
  selectable yet. `--rates` shows what the connected device offers.
- **Demo device.** It replays a fixed recording (131072 samples at 25 MHz),
  ignores `--samples`, `--threshold` and `--trigger`, and is only used with
  `--demo`.
- **Sample depth rounding.** Hardware rounds `--samples` up to its internal block
  size (e.g. 64000 -> 64512).
- Multi-stage (advanced/serial) triggers are not implemented; `--trigger` is
  the single-stage per-channel trigger.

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
