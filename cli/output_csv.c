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

/*
 * CSV: one row per sample, one column per enabled channel, value 0/1.
 * A leading comment records the samplerate, and a header row names the columns.
 */
int dsl_write_csv(const capture_t *c, FILE *f)
{
    uint64_t s;
    int col;

    if (c->num_channels <= 0)
        return 1;

    fprintf(f, "; samplerate=%llu\n", (unsigned long long)c->samplerate);
    if (c->has_trigger)
        fprintf(f, "; trigger_sample=%llu\n", (unsigned long long)c->trig_pos);

    /* Header row. */
    for (col = 0; col < c->num_channels; col++)
        fprintf(f, "%s%s", col ? "," : "", c->ch_name[col]);
    fputc('\n', f);

    /* Data rows. */
    for (s = 0; s < c->sample_count; s++) {
        for (col = 0; col < c->num_channels; col++)
            fprintf(f, "%s%d", col ? "," : "", cap_bit(c, col, s));
        fputc('\n', f);
    }

    return ferror(f) ? 1 : 0;
}
