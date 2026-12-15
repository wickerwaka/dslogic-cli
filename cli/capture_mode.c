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

#include <string.h>
#include <glib.h>

#include "../libsigrok4DSL/libsigrok.h"
#include "capture_mode.h"

void fmt_rate(uint64_t v, char *buf, size_t len)
{
    if (v >= 1000000000ULL && v % 1000000000ULL == 0)
        snprintf(buf, len, "%lluG", (unsigned long long)(v / 1000000000ULL));
    else if (v >= 1000000ULL && v % 1000000ULL == 0)
        snprintf(buf, len, "%lluM", (unsigned long long)(v / 1000000ULL));
    else if (v >= 1000ULL && v % 1000ULL == 0)
        snprintf(buf, len, "%lluk", (unsigned long long)(v / 1000ULL));
    else
        snprintf(buf, len, "%llu", (unsigned long long)v);
}

/* Approximate a large count with a k/M/G suffix, e.g. 268435456 -> 268.4M. */
static void fmt_approx(uint64_t v, char *buf, size_t len)
{
    if (v >= 1000000000ULL)
        snprintf(buf, len, "%.4gG", v / 1e9);
    else if (v >= 1000000ULL)
        snprintf(buf, len, "%.4gM", v / 1e6);
    else if (v >= 1000ULL)
        snprintf(buf, len, "%.4gk", v / 1e3);
    else
        snprintf(buf, len, "%llu", (unsigned long long)v);
}

const char *cap_mode_op_name(int op)
{
    return op == LO_OP_BUFFER ? "buffer" : "stream";
}

static int set_int16(int key, int v)
{
    return ds_set_actived_device_config(NULL, NULL, key,
                                        g_variant_new_int16((gint16)v));
}

static int get_int16(int key, int *out)
{
    GVariant *gv = NULL;
    if (ds_get_actived_device_config(NULL, NULL, key, &gv) != SR_OK || !gv)
        return -1;
    *out = g_variant_get_int16(gv);
    g_variant_unref(gv);
    return 0;
}

/* Read the active mode's samplerate list into m->rates. */
static void read_rates(struct cap_mode *m)
{
    GVariant *gl = NULL, *gr;
    m->nrates = 0;
    if (ds_get_actived_device_config_list(NULL, SR_CONF_SAMPLERATE, &gl)
            != SR_OK || !gl)
        return;
    gr = g_variant_lookup_value(gl, "samplerates", G_VARIANT_TYPE("at"));
    if (gr) {
        gsize n = 0;
        const uint64_t *r = g_variant_get_fixed_array(gr, &n,
                                                      sizeof(uint64_t));
        for (gsize i = 0; i < n && m->nrates < CAP_MODE_RATES; i++)
            m->rates[m->nrates++] = r[i];
        g_variant_unref(gr);
    }
    g_variant_unref(gl);
}

int cap_mode_collect(struct cap_mode *out, int max)
{
    static const int ops[2] = { LO_OP_STREAM, LO_OP_BUFFER };
    int n = 0;

    for (int o = 0; o < 2; o++) {
        int ids[CAP_MODE_MAX];
        char names[CAP_MODE_MAX][64];
        int nids = 0;
        GVariant *gl = NULL;
        const struct sr_list_item *it;

        if (set_int16(SR_CONF_OPERATION_MODE, ops[o]) != SR_OK)
            continue;
        if (ds_get_actived_device_config_list(NULL, SR_CONF_CHANNEL_MODE, &gl)
                != SR_OK || !gl)
            continue;
        /* The driver hands back a pointer to its static mode table. */
        it = (const struct sr_list_item *)(uintptr_t)g_variant_get_uint64(gl);
        g_variant_unref(gl);
        for (; it && it->id >= 0 && nids < CAP_MODE_MAX; it++) {
            ids[nids] = it->id;
            snprintf(names[nids], sizeof(names[nids]), "%s",
                     it->name ? it->name : "");
            nids++;
        }

        for (int i = 0; i < nids && n < max; i++) {
            struct cap_mode *m = &out[n];
            GVariant *gv = NULL;

            if (set_int16(SR_CONF_CHANNEL_MODE, ids[i]) != SR_OK)
                continue;
            memset(m, 0, sizeof(*m));
            m->op = ops[o];
            m->id = ids[i];
            snprintf(m->descr, sizeof(m->descr), "%s", names[i]);
            /* A channel-mode change re-creates the channels, all enabled. */
            m->num = (int)g_slist_length(ds_get_actived_device_channels());
            if (get_int16(SR_CONF_VLD_CH_NUM, &m->vld) != 0 || m->vld <= 0)
                m->vld = m->num;
            read_rates(m);
            if (m->op == LO_OP_BUFFER &&
                ds_get_actived_device_config(NULL, NULL, SR_CONF_HW_DEPTH,
                                             &gv) == SR_OK && gv) {
                /* depth is per channel with all m->num channels enabled */
                m->mem = g_variant_get_uint64(gv) * (uint64_t)m->num;
                g_variant_unref(gv);
            }
            if (m->num > 0 && m->nrates > 0)
                n++;
        }
    }
    return n;
}

int cap_mode_apply(const struct cap_mode *m)
{
    /* The operation mode resets the channel mode, so set it first. */
    if (set_int16(SR_CONF_OPERATION_MODE, m->op) != SR_OK)
        return -1;
    if (set_int16(SR_CONF_CHANNEL_MODE, m->id) != SR_OK)
        return -1;
    return 0;
}

const char *cap_mode_unfit(const struct cap_mode *m, int nsel, int maxidx,
                           uint64_t rate, uint64_t samples,
                           char *buf, size_t len)
{
    char a[24], b[24];

    if (maxidx >= m->num) {
        snprintf(buf, len, "has no channel %d", maxidx);
        return buf;
    }
    if (nsel > m->vld) {
        snprintf(buf, len, "allows %d channels, not %d", m->vld, nsel);
        return buf;
    }
    if (rate) {
        int ok = 0;
        for (int i = 0; i < m->nrates; i++)
            if (m->rates[i] == rate)
                ok = 1;
        if (!ok) {
            fmt_rate(rate, a, sizeof(a));
            snprintf(buf, len, "does not offer %s", a);
            return buf;
        }
    }
    if (m->op == LO_OP_BUFFER && nsel > 0 && samples > m->mem / nsel) {
        fmt_approx(samples, a, sizeof(a));
        fmt_approx(m->mem / nsel, b, sizeof(b));
        snprintf(buf, len, "holds %s samples on %d channels, not %s",
                 b, nsel, a);
        return buf;
    }
    return NULL;
}

int cap_mode_choose(const struct cap_mode *m, int n, const char *want_op,
                    int nsel, int maxidx, uint64_t rate, uint64_t samples)
{
    char why[128];

    for (int pass = 0; pass < 2; pass++) {
        int op = pass == 0 ? LO_OP_STREAM : LO_OP_BUFFER;
        if (strcmp(want_op, "auto") && strcmp(want_op, cap_mode_op_name(op)))
            continue;
        for (int i = 0; i < n; i++)
            if (m[i].op == op &&
                !cap_mode_unfit(&m[i], nsel, maxidx, rate, samples,
                                why, sizeof(why)))
                return i;
    }
    return -1;
}

void cap_mode_print(FILE *f, const struct cap_mode *m, int n,
                    const char *indent)
{
    for (int i = 0; i < n; i++) {
        char chans[48], lo[16], hi[16], range[40], mem[16];

        if (m[i].vld < m[i].num)
            snprintf(chans, sizeof(chans), "any %d of channels 0-%d",
                     m[i].vld, m[i].num - 1);
        else
            snprintf(chans, sizeof(chans), "channels 0-%d", m[i].num - 1);
        fmt_rate(m[i].rates[0], lo, sizeof(lo));
        fmt_rate(m[i].rates[m[i].nrates - 1], hi, sizeof(hi));
        snprintf(range, sizeof(range), "%s-%s", lo, hi);
        fprintf(f, "%s%s  %-24s %-10s", indent, cap_mode_op_name(m[i].op),
                chans, range);
        if (m[i].op == LO_OP_BUFFER && m[i].mem) {
            fmt_approx(m[i].mem, mem, sizeof(mem));
            fprintf(f, "  max -n = %s / channels", mem);
        } else {
            fprintf(f, "  no -n limit");
        }
        fprintf(f, "\n");
    }
}
