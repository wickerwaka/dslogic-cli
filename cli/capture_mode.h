/*
 * This file is part of dslogic-cli.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef DSL_CLI_CAPTURE_MODE_H
#define DSL_CLI_CAPTURE_MODE_H

#include <stdint.h>
#include <stdio.h>

/*
 * A DSLogic capture mode: an operation mode (stream: samples flow to the
 * host as they are taken; buffer: samples fill on-board memory first) plus
 * one of that operation mode's channel modes, which fix how many channels
 * exist and the samplerates on offer.
 */
#define CAP_MODE_MAX   32
#define CAP_MODE_RATES 48

struct cap_mode {
    int      op;           /* LO_OP_STREAM or LO_OP_BUFFER */
    int      id;           /* driver channel-mode id */
    char     descr[64];    /* driver description */
    int      num;          /* channels 0..num-1 exist in this mode */
    int      vld;          /* at most this many may be enabled at once */
    int      nrates;
    uint64_t rates[CAP_MODE_RATES];
    uint64_t mem;          /* buffer: memory in channel-samples (max samples
                              = mem / enabled channels); 0 for stream */
};

/*
 * Enumerate the active device's stream and buffer capture modes into out[].
 * This changes only host-side driver state; call cap_mode_apply() afterwards
 * to select the mode to capture with. Returns the number of modes found
 * (0 if the device has no selectable modes).
 */
int cap_mode_collect(struct cap_mode *out, int max);

/* Make m the active device's capture mode. Returns 0 on success. */
int cap_mode_apply(const struct cap_mode *m);

/*
 * Check whether m can capture nsel channels (highest index maxidx) at rate
 * (0 = unspecified) for samples samples. Returns NULL if it fits, else a
 * short reason written into buf.
 */
const char *cap_mode_unfit(const struct cap_mode *m, int nsel, int maxidx,
                           uint64_t rate, uint64_t samples,
                           char *buf, size_t len);

/*
 * Pick the mode to capture with: the first that fits, trying stream modes
 * before buffer modes (each in the driver's order, most channels first).
 * want_op is "auto", "stream" or "buffer". Returns an index or -1.
 */
int cap_mode_choose(const struct cap_mode *m, int n, const char *want_op,
                    int nsel, int maxidx, uint64_t rate, uint64_t samples);

/* Print one line per mode, each prefixed by indent. */
void cap_mode_print(FILE *f, const struct cap_mode *m, int n,
                    const char *indent);

/* "stream" or "buffer". */
const char *cap_mode_op_name(int op);

/* Format a rate/count exactly with a k/M/G suffix where it divides evenly. */
void fmt_rate(uint64_t v, char *buf, size_t len);

#endif
