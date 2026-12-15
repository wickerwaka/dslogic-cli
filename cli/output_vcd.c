/*
 * This file is part of the DSView project.
 *
 * Copyright (C) 2024 DSView headless CLI contributors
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

#include <stdlib.h>
#include "output.h"

/* VCD identifier for column `col`: a single printable char starting at '!'. */
static char vcd_id(int col)
{
    return (char)('!' + col); /* '!'==33; valid for up to ~90 channels */
}

/*
 * VCD: standard value-change dump. Timescale is one sample period, expressed in
 * picoseconds; each sample index maps to time = sample * tick_ps. Only level
 * changes are emitted (plus all initial values at time 0).
 */
int dsl_write_vcd(const capture_t *c, FILE *f)
{
    uint64_t s, tick_ps;
    int col;
    int *prev;

    if (c->num_channels <= 0)
        return 1;

    /* Sample period in ps; guard against an unset samplerate. */
    tick_ps = c->samplerate ? (uint64_t)(1000000000000ULL / c->samplerate) : 1;
    if (tick_ps == 0)
        tick_ps = 1;

    fprintf(f, "$version dslogic-cli " DSLOGIC_CLI_VERSION " $end\n");
    fprintf(f, "$comment samplerate %llu Hz $end\n",
            (unsigned long long)c->samplerate);
    fprintf(f, "$timescale %llu ps $end\n", (unsigned long long)tick_ps);
    fprintf(f, "$scope module dsl $end\n");
    for (col = 0; col < c->num_channels; col++)
        fprintf(f, "$var wire 1 %c %s $end\n", vcd_id(col), c->ch_name[col]);
    fprintf(f, "$upscope $end\n");
    fprintf(f, "$enddefinitions $end\n");

    if (c->sample_count == 0)
        return ferror(f) ? 1 : 0;

    prev = malloc(sizeof(int) * (size_t)c->num_channels);
    if (!prev)
        return 1;

    /* Initial values at time 0. */
    fprintf(f, "#0\n");
    fprintf(f, "$dumpvars\n");
    for (col = 0; col < c->num_channels; col++) {
        prev[col] = cap_bit(c, col, 0);
        fprintf(f, "%d%c\n", prev[col], vcd_id(col));
    }
    fprintf(f, "$end\n");

    /* Subsequent changes. */
    for (s = 1; s < c->sample_count; s++) {
        int header_done = 0;
        for (col = 0; col < c->num_channels; col++) {
            int v = cap_bit(c, col, s);
            if (v != prev[col]) {
                if (!header_done) {
                    /* $timescale is one sample period, so the
                     * timestamp is the sample index. */
                    fprintf(f, "#%llu\n", (unsigned long long)s);
                    header_done = 1;
                }
                fprintf(f, "%d%c\n", v, vcd_id(col));
                prev[col] = v;
            }
        }
    }

    free(prev);
    return ferror(f) ? 1 : 0;
}
