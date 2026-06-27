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

#ifndef DSL_CLI_OUTPUT_H
#define DSL_CLI_OUTPUT_H

#include <stdint.h>
#include <stdio.h>

#define CAP_MAX_CHANNELS 64
#define CAP_NAME_LEN     64

/*
 * Holds a finished logic capture as the raw, channel-interleaved sample stream
 * delivered by the hardware (LA_CROSS_DATA format), plus the metadata needed to
 * decode and label it.
 *
 * Data layout (LA_CROSS_DATA, see DSView/pv/data/logicsnapshot.cpp
 * append_cross_payload): the stream is a sequence of 64-bit little-endian words.
 * For N enabled channels, every group of N consecutive words holds 64 samples
 * for each channel in turn (word 0 = channel-column 0 samples 0..63, word 1 =
 * channel-column 1 samples 0..63, ... word N = channel-column 0 samples
 * 64..127, ...). LSB of a word is the earliest sample.
 */
typedef struct {
    uint8_t  *data;          /* concatenated raw cross-data bytes */
    uint64_t  len;           /* bytes used in data */
    uint64_t  cap;           /* bytes allocated for data */

    int       num_channels;  /* N = number of enabled channels (columns) */
    int       ch_index[CAP_MAX_CHANNELS];          /* hw channel index per column */
    char      ch_name[CAP_MAX_CHANNELS][CAP_NAME_LEN]; /* display name per column */

    uint64_t  samplerate;    /* Hz */
    uint64_t  sample_count;  /* total samples captured */
    uint64_t  trig_pos;      /* trigger sample position (0 if no/early trigger) */
    int       has_trigger;   /* non-zero if a trigger fired */
} capture_t;

/* Append raw bytes from one SR_DF_LOGIC packet to the capture buffer. */
int  cap_append(capture_t *c, const void *bytes, uint64_t n);

/* Free the data buffer. */
void cap_free(capture_t *c);

/*
 * Return the logic level (0/1) of channel column `col` at absolute sample
 * index `sample`. Caller must ensure col < num_channels and
 * sample < sample_count.
 */
static inline int cap_bit(const capture_t *c, int col, uint64_t sample)
{
    const uint64_t *words = (const uint64_t *)c->data;
    uint64_t widx = (sample / 64) * (uint64_t)c->num_channels + (uint64_t)col;
    return (int)((words[widx] >> (sample % 64)) & 1ULL);
}

/* Writers. Return 0 on success, non-zero on error. */
int dsl_write_csv(const capture_t *c, FILE *f);
int dsl_write_vcd(const capture_t *c, FILE *f);

#endif /* DSL_CLI_OUTPUT_H */
