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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "trigger_parse.h"
#include "output.h"
#include "../libsigrok4DSL/libsigrok.h"

/*
 * Map a user condition token to the libsigrok4DSL simple-trigger char.
 * Mirrors DSView/pv/view/logicsignal.cpp::commit_trig().
 *   r/rising  -> 'R'    f/falling -> 'F'
 *   1/high    -> '1'    0/low     -> '0'
 *   e/edge    -> 'C'    x/none    -> 'X'
 */
static int cond_to_char(const char *tok, char *out)
{
    if (!strcasecmp(tok, "r") || !strcasecmp(tok, "rising") ||
        !strcasecmp(tok, "rise"))
        *out = 'R';
    else if (!strcasecmp(tok, "f") || !strcasecmp(tok, "falling") ||
             !strcasecmp(tok, "fall"))
        *out = 'F';
    else if (!strcmp(tok, "1") || !strcasecmp(tok, "high") ||
             !strcasecmp(tok, "h"))
        *out = '1';
    else if (!strcmp(tok, "0") || !strcasecmp(tok, "low") ||
             !strcasecmp(tok, "l"))
        *out = '0';
    else if (!strcasecmp(tok, "e") || !strcasecmp(tok, "edge") ||
             !strcasecmp(tok, "c"))
        *out = 'C';
    else if (!strcasecmp(tok, "x") || !strcasecmp(tok, "none"))
        *out = 'X';
    else
        return -1;
    return 0;
}

/*
 * Resolve a channel key to an index. A key matches a channel name first
 * (exact, case-sensitive), then falls back to a numeric index with an
 * optional "ch" prefix. `names[i]` is the effective name of channel i (or ""),
 * for i in [0, nchan).
 */
static int resolve_channel(const char *key,
                           const char (*names)[CAP_NAME_LEN], int nchan)
{
    char *endp;
    long idx;
    const char *num;

    /* name match takes precedence so user names can shadow numbers */
    if (names) {
        for (int i = 0; i < nchan; i++) {
            if (names[i][0] && strcmp(key, names[i]) == 0)
                return i;
        }
    }

    /* numeric fallback, with optional "ch" prefix */
    num = key;
    if ((num[0] == 'c' || num[0] == 'C') && (num[1] == 'h' || num[1] == 'H') &&
        isdigit((unsigned char)num[2]))
        num += 2;
    idx = strtol(num, &endp, 10);
    if (num == endp || *endp != '\0' || idx < 0 || idx >= MaxTriggerProbes)
        return -1;
    return (int)idx;
}

/* Parse one "KEY=COND" clause (KEY = channel name or index) into index + cond. */
static int parse_clause(char *clause, const char (*names)[CAP_NAME_LEN],
                        int nchan, int *idx_out, char *char_out)
{
    char *eq, *key, *val;
    int idx;

    eq = strchr(clause, '=');
    if (!eq)
        return -1;
    *eq = '\0';
    key = clause;
    val = eq + 1;

    if (*key == '\0' || *val == '\0')
        return -1;

    idx = resolve_channel(key, names, nchan);
    if (idx < 0)
        return -2;

    if (cond_to_char(val, char_out) != 0)
        return -3;

    *idx_out = idx;
    return 0;
}

int trigger_parse_simple(const char *spec, int pos_percent,
                         const char (*names)[CAP_NAME_LEN], int nchan)
{
    char *buf, *save, *clause;
    int any = 0;

    if (pos_percent < 0)
        pos_percent = 0;
    if (pos_percent > 100)
        pos_percent = 100;

    /* Simple, single-stage, level/edge-per-channel trigger. */
    ds_trigger_set_mode(SIMPLE_TRIGGER);
    ds_trigger_set_pos((uint16_t)pos_percent);

    if (!spec || !*spec)
        return 0;

    buf = strdup(spec);
    if (!buf)
        return -1;

    clause = strtok_r(buf, ",", &save);
    while (clause) {
        int idx;
        char ch;

        /* trim leading spaces */
        while (*clause == ' ')
            clause++;

        char orig[CAP_NAME_LEN + 32];
        snprintf(orig, sizeof(orig), "%s", clause);
        int perr = parse_clause(clause, names, nchan, &idx, &ch);
        if (perr != 0) {
            if (perr == -2)
                fprintf(stderr, "dslogic-cli: invalid trigger clause '%s': "
                        "'%s' is not a channel index or --name'd channel "
                        "(names are case-sensitive)\n", orig, clause);
            else if (perr == -3)
                fprintf(stderr, "dslogic-cli: invalid trigger clause '%s': "
                        "condition must be R, F, 1, 0, E or X\n", orig);
            else
                fprintf(stderr, "dslogic-cli: invalid trigger clause '%s': "
                        "expected CHANNEL=CONDITION, e.g. 0=R or SCL=F\n",
                        orig);
            free(buf);
            return -1;
        }

        ds_trigger_probe_set((uint16_t)idx, (unsigned char)ch, 'X');
        if (ch != 'X') {
            ds_trigger_set_en(1);
            any = 1;
        }
        clause = strtok_r(NULL, ",", &save);
    }

    free(buf);
    return any;
}
