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
 *
 * dslogic-cli: headless logic-analyzer capture for DreamSourceLab DSLogic
 * devices. Drives the same high-level ds_* C API that the DSView GUI uses,
 * with no Qt dependency, and writes the captured logic samples to CSV or VCD.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <getopt.h>
#include <unistd.h>
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <glib.h>

#include "../libsigrok4DSL/libsigrok.h"
#include "output.h"
#include "trigger_parse.h"
#include "capture_mode.h"

/* ---- global capture state shared with the datafeed callback ---- */
static capture_t g_cap;
static volatile int g_collect_done;   /* set by event callback */
static volatile int g_collect_error;
/* Record the trigger position only when --trigger was given: hardware also
   reports position 0 for an untriggered capture. */
static int g_want_trigger;
static volatile sig_atomic_t g_interrupted;  /* Ctrl-C / SIGTERM */

static void on_signal(int sig)
{
    (void)sig;
    g_interrupted = 1;
}
static int g_verbose;

/*
 * All command-line / config-file options live here so a single set_opt() can be
 * fed by both getopt and the config-file parser. The have_* flags mark options
 * that were explicitly set (so a config value isn't clobbered by an unset CLI
 * default, and so device defaults are kept when an option is absent).
 */
struct options {
    int list, rates, demo, device, verbose, timeout, trigpos;
    int have_samplerate; uint64_t samplerate;
    int have_samples;    uint64_t samples;
    int have_threshold;  double   threshold;
    int have_channels;   char channels[256];
    int have_trigger;    char trigger[512];
    char format[8];
    char mode[8];        /* auto, stream or buffer */
    char output[1024];
    int have_resdir;     char resdir[1024];
    char names[CAP_MAX_CHANNELS][CAP_NAME_LEN];
    int  name_set[CAP_MAX_CHANNELS];
};

/* ---------------------------------------------------------------- */
/* capture buffer helpers (declared in output.h)                     */
/* ---------------------------------------------------------------- */
int cap_append(capture_t *c, const void *bytes, uint64_t n)
{
    if (n == 0)
        return 0;
    if (c->len + n > c->cap) {
        uint64_t newcap = c->cap ? c->cap * 2 : (1u << 20);
        while (newcap < c->len + n)
            newcap *= 2;
        uint8_t *p = realloc(c->data, newcap);
        if (!p)
            return -1;
        c->data = p;
        c->cap = newcap;
    }
    memcpy(c->data + c->len, bytes, n);
    c->len += n;
    return 0;
}

void cap_free(capture_t *c)
{
    free(c->data);
    c->data = NULL;
    c->len = c->cap = 0;
}

/* ---------------------------------------------------------------- */
/* callbacks                                                         */
/* ---------------------------------------------------------------- */
static void on_event(int event)
{
    if (g_verbose)
        fprintf(stderr, "dslogic-cli: event %d\n", event);

    switch (event) {
    case DS_EV_COLLECT_TASK_END:
    case DS_EV_COLLECT_TASK_END_BY_DETACHED:
        g_collect_done = 1;
        break;
    case DS_EV_COLLECT_TASK_END_BY_ERROR:
    case DS_EV_DEVICE_SPEED_NOT_MATCH:
        g_collect_error = 1;
        g_collect_done = 1;
        break;
    default:
        break;
    }
}

static void on_data(const struct sr_dev_inst *sdi,
                    const struct sr_datafeed_packet *packet)
{
    (void)sdi;

    switch (packet->type) {
    case SR_DF_LOGIC: {
        const struct sr_datafeed_logic *logic = packet->payload;
        if (logic->format != LA_CROSS_DATA) {
            fprintf(stderr, "dslogic-cli: unsupported logic format %d\n",
                    logic->format);
            g_collect_error = 1;
            return;
        }
        if (cap_append(&g_cap, logic->data, logic->length) != 0) {
            fprintf(stderr, "dslogic-cli: out of memory buffering samples\n");
            g_collect_error = 1;
        }
        break;
    }
    case SR_DF_TRIGGER: {
        const struct ds_trigger_pos *tp = packet->payload;
        if (tp && (tp->status & 0x01) && g_want_trigger) {
            g_cap.has_trigger = 1;
            g_cap.trig_pos = tp->real_pos;
        }
        break;
    }
    case SR_DF_OVERFLOW:
        fprintf(stderr, "dslogic-cli: warning: data overflow\n");
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- */
/* small parsing helpers                                             */
/* ---------------------------------------------------------------- */

/* Parse a number with optional k/M/G (decimal) suffix. Returns 0 on success. */
static int parse_si(const char *s, uint64_t *out)
{
    char *end;
    double v;

    errno = 0;
    v = strtod(s, &end);
    if (end == s || v < 0)
        return -1;
    while (*end == ' ')
        end++;
    switch (*end) {
    case 'k': case 'K': v *= 1e3;  end++; break;
    case 'm': case 'M': v *= 1e6;  end++; break;
    case 'g': case 'G': v *= 1e9;  end++; break;
    case '\0': break;
    default: return -1;
    }
    if (*end != '\0' && strcasecmp(end, "hz") != 0)  /* allow "16MHz" */
        return -1;
    *out = (uint64_t)(v + 0.5);
    return 0;
}

/*
 * Parse a channel selection like "0,1,2-7,15" into a 0/1 mask over channels.
 * Returns the count of selected channels, or -1 on error.
 */
static int parse_channels(const char *s, uint8_t *mask, int maxch)
{
    char *buf = strdup(s), *save, *tok;
    int count = 0;

    if (!buf)
        return -1;
    memset(mask, 0, (size_t)maxch);

    tok = strtok_r(buf, ",", &save);
    while (tok) {
        char *dash = strchr(tok, '-');
        long a, b;
        char *e;
        if (dash) {
            *dash = '\0';
            a = strtol(tok, &e, 10);
            if (*e) { free(buf); return -1; }
            b = strtol(dash + 1, &e, 10);
            if (*e) { free(buf); return -1; }
        } else {
            a = b = strtol(tok, &e, 10);
            if (*e) { free(buf); return -1; }
        }
        if (a < 0 || b < 0 || a > b || b >= maxch) {
            free(buf);
            return -1;
        }
        for (long i = a; i <= b; i++) {
            if (!mask[i]) {
                mask[i] = 1;
                count++;
            }
        }
        tok = strtok_r(NULL, ",", &save);
    }
    free(buf);
    return count;
}

/* ---------------------------------------------------------------- */
/* samplerate validation                                             */
/* ---------------------------------------------------------------- */
/*
 * Check a requested samplerate against the rates the active device reports
 * for its current channel configuration. Returns 0 if supported (or if the
 * device reports no list), -1 after printing the valid rates otherwise.
 */
/* Print the active device's valid samplerates, space-separated, to f. */
static void print_rates(FILE *f)
{
    GVariant *gl = NULL, *gr;
    if (ds_get_actived_device_config_list(NULL, SR_CONF_SAMPLERATE, &gl)
            != SR_OK || !gl) {
        fprintf(f, " (device reports no list)");
        return;
    }
    gr = g_variant_lookup_value(gl, "samplerates", G_VARIANT_TYPE("at"));
    if (gr) {
        gsize n = 0;
        const uint64_t *rates = g_variant_get_fixed_array(gr, &n,
                                                          sizeof(uint64_t));
        for (gsize i = 0; i < n; i++) {
            char b[32];
            fmt_rate(rates[i], b, sizeof(b));
            fprintf(f, " %s", b);
        }
        g_variant_unref(gr);
    }
    g_variant_unref(gl);
}

static int check_samplerate(uint64_t want)
{
    GVariant *gl = NULL, *gr;
    const uint64_t *rates;
    gsize n = 0;
    int ok = 1;

    if (ds_get_actived_device_config_list(NULL, SR_CONF_SAMPLERATE, &gl)
            != SR_OK || !gl)
        return 0;
    gr = g_variant_lookup_value(gl, "samplerates", G_VARIANT_TYPE("at"));
    if (gr) {
        rates = g_variant_get_fixed_array(gr, &n, sizeof(uint64_t));
        if (n > 0) {
            ok = 0;
            for (gsize i = 0; i < n; i++)
                if (rates[i] == want)
                    ok = 1;
        }
        if (!ok) {
            char b[32];
            fmt_rate(want, b, sizeof(b));
            fprintf(stderr, "dslogic-cli: samplerate %s is not supported by "
                    "this device; valid rates:", b);
            print_rates(stderr);
            fprintf(stderr, "\n");
        }
        g_variant_unref(gr);
    }
    g_variant_unref(gl);
    return ok ? 0 : -1;
}

/* ---------------------------------------------------------------- */
/* resource dir resolution                                           */
/* ---------------------------------------------------------------- */
/*
 * Resolve the resource *base* directory. This base contains both the
 * firmware/bitstream files (in <base>/res, used as DS_RES_PATH) and the demo
 * sample data (in <base>/demo, used as DS_USR_PATH by the demo driver).
 */
/*
 * Directory holding the executable, from argv[0] (searched in $PATH when it
 * has no directory part), or NULL. Used to find res/ beside a binary
 * unpacked from a release archive.
 */
static char *exe_dir(const char *argv0)
{
    char *prog, *dir;

    if (!argv0 || !*argv0)
        return NULL;
    prog = g_find_program_in_path(argv0);
    if (!prog)
        return NULL;
    dir = g_path_get_dirname(prog);
    g_free(prog);
    return dir;
}

static const char *resolve_res_dir(const char *opt, const char *argv0)
{
    static char path[512];
    const char *env;
    char *dir;

    if (opt && *opt) {
        snprintf(path, sizeof(path), "%s", opt);
        return path;
    }
    env = getenv("DSLOGIC_CLI_RES_DIR");
    if (!env || !*env)
        env = getenv("DSVIEW_RES_DIR"); /* legacy name */
    if (env && *env) {
        snprintf(path, sizeof(path), "%s", env);
        return path;
    }
    if ((dir = exe_dir(argv0)) != NULL) {
        char probe[600];
        snprintf(probe, sizeof(probe), "%s/res", dir);
        if (g_file_test(probe, G_FILE_TEST_IS_DIR)) {
            snprintf(path, sizeof(path), "%s", dir);
            g_free(dir);
            return path;
        }
        g_free(dir);
    }
    if (g_file_test(DSLOGIC_CLI_INSTALL_RES "/res", G_FILE_TEST_IS_DIR))
        return DSLOGIC_CLI_INSTALL_RES;
    if (g_file_test(DSLOGIC_CLI_SOURCE_RES "/res", G_FILE_TEST_IS_DIR))
        return DSLOGIC_CLI_SOURCE_RES;
    return DSLOGIC_CLI_SOURCE_RES; /* last resort; driver will complain if missing */
}

/* ---------------------------------------------------------------- */
/* option handling shared by the command line and the config file    */
/* ---------------------------------------------------------------- */

/* Interpret a flag value: NULL or 1/true/yes/on -> true; 0/false/no/off ->
 * false; anything else -> -1 (error). */
static int truthy(const char *v)
{
    if (!v || !*v)
        return 1;
    if (!strcasecmp(v, "1") || !strcasecmp(v, "true") ||
        !strcasecmp(v, "yes") || !strcasecmp(v, "on"))
        return 1;
    if (!strcasecmp(v, "0") || !strcasecmp(v, "false") ||
        !strcasecmp(v, "no") || !strcasecmp(v, "off"))
        return 0;
    return -1;
}

/*
 * Parse a names spec "IDX=NAME[,IDX=NAME...]" into opts. The IDX part may carry
 * an optional "ch" prefix; NAME is taken literally up to the next comma (so it
 * may contain '/', '#', '=', etc.). Later entries override earlier ones.
 */
static int parse_names(struct options *o, const char *spec)
{
    char *buf = strdup(spec), *save, *clause;
    if (!buf)
        return -1;

    clause = strtok_r(buf, ",", &save);
    while (clause) {
        char *eq, *key, *endp;
        long idx;

        while (*clause == ' ' || *clause == '\t')
            clause++;
        eq = strchr(clause, '=');
        if (!eq) {
            fprintf(stderr, "dslogic-cli: bad name spec (need IDX=NAME): '%s'\n",
                    clause);
            free(buf);
            return -1;
        }
        *eq = '\0';
        key = clause;
        if ((key[0] == 'c' || key[0] == 'C') &&
            (key[1] == 'h' || key[1] == 'H') && isdigit((unsigned char)key[2]))
            key += 2;
        idx = strtol(key, &endp, 10);
        if (key == endp || *endp != '\0' || idx < 0 || idx >= CAP_MAX_CHANNELS) {
            fprintf(stderr, "dslogic-cli: bad channel index in name spec: '%s'\n",
                    clause);
            free(buf);
            return -1;
        }
        snprintf(o->names[idx], CAP_NAME_LEN, "%s", eq + 1);
        o->name_set[idx] = 1;
        clause = strtok_r(NULL, ",", &save);
    }
    free(buf);
    return 0;
}

/* Apply one key=value option. Returns 0 on success, -1 on error. */
static int set_opt(struct options *o, const char *key, const char *val)
{
    int b;

    if (!strcmp(key, "list")) {
        if ((b = truthy(val)) < 0) goto badbool;
        o->list = b;
    } else if (!strcmp(key, "rates")) {
        if ((b = truthy(val)) < 0) goto badbool;
        o->rates = b;
    } else if (!strcmp(key, "demo")) {
        if ((b = truthy(val)) < 0) goto badbool;
        o->demo = b;
    } else if (!strcmp(key, "verbose")) {
        if ((b = truthy(val)) < 0) goto badbool;
        o->verbose = b;
    } else if (!strcmp(key, "device")) {
        o->device = atoi(val ? val : "0");
    } else if (!strcmp(key, "channels")) {
        snprintf(o->channels, sizeof(o->channels), "%s", val ? val : "");
        o->have_channels = 1;
    } else if (!strcmp(key, "samplerate")) {
        if (!val || parse_si(val, &o->samplerate)) {
            fprintf(stderr, "dslogic-cli: bad samplerate: '%s'\n", val ? val : "");
            return -1;
        }
        o->have_samplerate = 1;
    } else if (!strcmp(key, "samples")) {
        if (!val || parse_si(val, &o->samples)) {
            fprintf(stderr, "dslogic-cli: bad samples: '%s'\n", val ? val : "");
            return -1;
        }
        o->have_samples = 1;
    } else if (!strcmp(key, "threshold")) {
        o->threshold = atof(val ? val : "0");
        o->have_threshold = 1;
    } else if (!strcmp(key, "trigger")) {
        snprintf(o->trigger, sizeof(o->trigger), "%s", val ? val : "");
        o->have_trigger = 1;
    } else if (!strcmp(key, "trigger-pos")) {
        o->trigpos = atoi(val ? val : "0");
    } else if (!strcmp(key, "timeout")) {
        o->timeout = atoi(val ? val : "0");
    } else if (!strcmp(key, "mode")) {
        if (!val || (strcmp(val, "auto") && strcmp(val, "stream") &&
                     strcmp(val, "buffer"))) {
            fprintf(stderr, "dslogic-cli: --mode must be auto, stream or "
                    "buffer, not '%s'\n", val ? val : "");
            return -1;
        }
        snprintf(o->mode, sizeof(o->mode), "%s", val);
    } else if (!strcmp(key, "format")) {
        snprintf(o->format, sizeof(o->format), "%s", val ? val : "");
    } else if (!strcmp(key, "output")) {
        snprintf(o->output, sizeof(o->output), "%s", val ? val : "");
    } else if (!strcmp(key, "res-dir")) {
        snprintf(o->resdir, sizeof(o->resdir), "%s", val ? val : "");
        o->have_resdir = 1;
    } else if (!strcmp(key, "name")) {
        if (!val || parse_names(o, val))
            return -1;
    } else {
        fprintf(stderr, "dslogic-cli: unknown option '%s'\n", key);
        return -1;
    }
    return 0;

badbool:
    fprintf(stderr, "dslogic-cli: option '%s' wants a boolean, got '%s'\n",
            key, val);
    return -1;
}

/* Trim leading/trailing ASCII whitespace in place; returns the start. */
static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' ||
                     e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
    return s;
}

/*
 * Load options from a config file. Format: "key = value", one per line. Blank
 * lines and lines whose first non-blank character is '#' or ';' are comments.
 * A '#' inside a value (after '=') is kept, so channel names may contain '#'.
 * The 'config' key is rejected here to avoid recursion.
 */
static int load_config(struct options *o, const char *path)
{
    FILE *f = fopen(path, "r");
    char line[1024];
    int lineno = 0, rc = 0;

    if (!f) {
        fprintf(stderr, "dslogic-cli: cannot open config '%s': %s\n",
                path, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        char *s, *eq, *key, *val;
        lineno++;
        s = trim(line);
        if (*s == '\0' || *s == '#' || *s == ';')
            continue;
        eq = strchr(s, '=');
        if (!eq) {
            fprintf(stderr, "dslogic-cli: %s:%d: expected key=value\n",
                    path, lineno);
            rc = -1;
            break;
        }
        *eq = '\0';
        key = trim(s);
        val = trim(eq + 1);
        /* An inline comment starts at '#' or ';' preceded by whitespace, so
         * names like "CS#" survive but "x = 1  # note" works. */
        for (char *p = val; *p; p++) {
            if ((*p == '#' || *p == ';') && p > val &&
                (p[-1] == ' ' || p[-1] == '\t')) {
                *p = '\0';
                val = trim(val);
                break;
            }
        }
        if (!strcmp(key, "config")) {
            fprintf(stderr, "dslogic-cli: %s:%d: nested 'config' ignored\n",
                    path, lineno);
            continue;
        }
        if (set_opt(o, key, val) != 0) {
            fprintf(stderr, "dslogic-cli: %s:%d: bad option\n", path, lineno);
            rc = -1;
            break;
        }
    }
    fclose(f);
    return rc;
}

/* Find a --config / -C argument in argv before running getopt. */
static const char *find_config_arg(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--config") || !strcmp(argv[i], "-C"))
            return (i + 1 < argc) ? argv[i + 1] : NULL;
        if (!strncmp(argv[i], "--config=", 9))
            return argv[i] + 9;
        if (!strncmp(argv[i], "-C", 2) && argv[i][2])
            return argv[i] + 2;
    }
    return NULL;
}

/* ---------------------------------------------------------------- */
static void usage(FILE *f)
{
    fputs(
"Usage: dslogic-cli [options]\n"
"\n"
"Capture digital logic from a DreamSourceLab DSLogic analyzer over USB and\n"
"write it as CSV or VCD. Each run does one capture: configure, wait for the\n"
"trigger (if any), record N samples, write the file, exit. Data goes to\n"
"--output (stdout by default); messages and errors go to stderr.\n"
"\n"
"EXIT STATUS\n"
"  0    capture completed and was written\n"
"  1    error (bad option, no device, unsupported setting, I/O); see stderr.\n"
"       No output is written, except a partial file on a write error.\n"
"  2    --timeout expired first (e.g. trigger never fired); what was recorded,\n"
"       possibly no samples, was still written\n"
"  130  interrupted by Ctrl-C/SIGTERM; what was recorded was still written\n"
"\n"
"DEVICE SELECTION\n"
"  -l, --list             list connected DSLogic devices, one per line as\n"
"                         \"[N] MODEL\" (e.g. \"[0] DSLogic U3Pro16\"), and exit\n"
"  -d, --device N         use device N (0-based index from --list; default 0).\n"
"                         Indexes follow USB detection order, so with several\n"
"                         devices check --list rather than assuming.\n"
"      --rates            print the selected device's channels, samplerates\n"
"                         and capture modes (see CAPTURE MODES), and exit.\n"
"                         Combine with -d or --demo.\n"
"      --demo             use the built-in demo device instead of hardware (see\n"
"                         DEMO DEVICE); it is never used or listed otherwise\n"
"\n"
"CAPTURE SETTINGS\n"
"  Every run starts from the hardware defaults, not from the previous run:\n"
"  -r 1M, -n 1M (1 s), --threshold 1.0. Set what matters to you explicitly.\n"
"\n"
"  -c, --channels SPEC    channels to record: 0-based indexes and ranges, e.g.\n"
"                         0,1,4-7 (default: all; DSLogic has 16, U3Pro32 has 32)\n"
"      --name SPEC        name channels: IDX=NAME[,IDX=NAME...], e.g.\n"
"                         \"0=SCL,1=SDA\". Repeatable; a later name for the same\n"
"                         index wins. Names become the CSV/VCD column headers\n"
"                         and can be used in --trigger. No ',' or spaces in\n"
"                         names; '/', '#', '-' and '_' are fine. A channel\n"
"                         without a name is called by its bare index, e.g. 3.\n"
"  -r, --samplerate RATE  samples per second; suffix k, M or G (any case,\n"
"                         optionally followed by Hz), e.g. 1M, 10MHz. Sample\n"
"                         at 4-10x the fastest signal frequency (e.g. 10M-20M\n"
"                         for a 2 MHz clock, 1M-2M for 115200 baud UART), and\n"
"                         fast enough that the shortest pulse spans several\n"
"                         samples. Rates come from a fixed list per model,\n"
"                         e.g. DSLogic Plus: 50k 100k 200k 400k 500k 1M 2M 4M\n"
"                         5M 10M 20M 25M 50M 100M 200M 400M. Which rates work\n"
"                         depends on the channels and N (see CAPTURE MODES);\n"
"                         run --rates for the exact list. A rate no mode\n"
"                         offers for your channels exits with status 1 and\n"
"                         explains why.\n"
"  -n, --samples N        total samples per channel, including the pre-trigger\n"
"                         part; suffix k, M or G (x1e3, x1e6, x1e9; any case),\n"
"                         e.g. 1M. Duration = N / RATE (1M at 10M = 0.1 s).\n"
"                         Hardware may round N up to its block size, so the\n"
"                         output can have slightly more samples than asked.\n"
"                         Buffer modes cap N at memory / enabled channels.\n"
"      --threshold VOLTS  input threshold in volts for all channels: above it\n"
"                         reads 1. Use about half the logic supply, e.g. 1.6\n"
"                         for 3.3 V logic, 0.9 for 1.8 V, 2.5 for 5 V.\n"
"\n"
"CAPTURE MODES\n"
"  A DSLogic captures in one of several modes. Stream modes send samples to\n"
"  the computer as they are taken: no length limit, but the rate is limited\n"
"  (typically 20M with 16 channels, more with fewer). Buffer modes record\n"
"  into the analyzer's memory first: higher rates, but N is limited by memory\n"
"  and fast modes only have the low-numbered channels. DSLogic Plus example:\n"
"      stream  channels 0-15            up to 20M\n"
"      stream  any 3 of channels 0-15   up to 100M\n"
"      buffer  channels 0-15            up to 100M, N <= 16.8M\n"
"      buffer  channels 0-3             up to 400M, N <= 67.1M\n"
"  The mode is chosen for you: the first that fits -c, -r and -n, trying\n"
"  stream modes before buffer modes and more channels before fewer. Without\n"
"  -c all channels are requested, which rules out the fast modes, so name\n"
"  the channels you need. \"-c 0-3 -r 400M\" just works on a Plus, while\n"
"  \"-c 4-7 -r 400M\" fails (use channels 0-3). If nothing fits, the error\n"
"  lists every mode and why it does not fit. --rates lists each mode's\n"
"  channels, rates and depth limit for the connected model.\n"
"      --mode MODE        auto (default), stream or buffer: consider only that\n"
"                         kind. Use --mode buffer to record into the\n"
"                         analyzer's memory even when streaming would fit,\n"
"                         e.g. if a busy USB bus makes streaming fail.\n"
"\n"
"TRIGGER\n"
"  -t, --trigger SPEC     start recording when a condition is met. SPEC is a\n"
"                         comma-separated list of CHANNEL=COND, where CHANNEL is\n"
"                         an index (0, 7, or ch7) or a --name'd channel (exact,\n"
"                         case-sensitive). All clauses must hold at once (AND).\n"
"                         COND: R rising edge, F falling edge, 1 high, 0 low,\n"
"                               E either edge, X don't care.\n"
"                         Normally use one edge clause plus any level clauses:\n"
"                         it fires on the sample where the edge occurs while\n"
"                         every level clause holds.\n"
"                         Example: -t \"3=F\" or -t \"CS#=F,CLK=1\".\n"
"                         Without --trigger, recording starts immediately.\n"
"      --trigger-pos PCT  percent of the N samples to keep from before the\n"
"                         trigger, 0-100 (default 0), e.g. -n 1M\n"
"                         --trigger-pos 25 puts the trigger near sample\n"
"                         250000. The trigger is not held off while that\n"
"                         part fills, so if it fires sooner it lands earlier.\n"
"                         The exact index is the CSV's \"; trigger_sample=K\".\n"
"  -T, --timeout SEC      stop after SEC seconds (default 30; 0 = never) and\n"
"                         exit with status 2. The clock starts when the capture\n"
"                         starts and covers the wait for the trigger plus the\n"
"                         recording (N / RATE), so allow for both; for a rare\n"
"                         event use -T 0 or a limit well beyond the wait.\n"
"\n"
"OUTPUT\n"
"  -f, --format FMT       csv (default) or vcd. Not inferred from the filename.\n"
"  -o, --output FILE      output path, or '-' for stdout (default)\n"
"\n"
"  CSV: line 1 is \"; samplerate=HZ\". With --trigger, line 2 is\n"
"  \"; trigger_sample=K\", the index of the sample where it fired (absent if\n"
"  it never fired). Then a header of channel names (a channel without a\n"
"  name is shown by its index), then one line per sample with a 0/1 column\n"
"  per recorded channel in ascending index order. Sample k is at time\n"
"  k / samplerate seconds, on line k+3 (k+4 with the trigger line). Lines\n"
"  starting with ';' are comments; skip them when parsing. A file with no\n"
"  0/1 lines recorded no samples. Example:\n"
"      ; samplerate=10000000\n"
"      ; trigger_sample=1000\n"
"      SCL,SDA\n"
"      1,1\n"
"      1,0\n"
"  VCD: standard value change dump (for GTKWave, PulseView, sigrok, etc.).\n"
"  $timescale is one sample period (e.g. 100000 ps at 10M), so timestamp #k\n"
"  is sample k; signals are named after the channels.\n"
"  Files written after a timeout or Ctrl-C are complete and well formed.\n"
"\n"
"CONFIG FILE\n"
"  -C, --config FILE      read options from FILE, then apply the command line\n"
"                         on top (command-line options win; a command-line\n"
"                         --name replaces the file's name for that index only).\n"
"                         FILE has one \"key = value\" per line; keys are the\n"
"                         long option names without '--'.\n"
"                         The value is everything after the first '=', trimmed,\n"
"                         unquoted (so \"name = 4=CS#\" and \"trigger = CS#=F\"\n"
"                         work). Switches (demo, list, rates, verbose) take\n"
"                         true/false. A line starting with '#' or ';', or text\n"
"                         after \" #\" or \" ;\", is a comment.\n"
"                         Example:\n"
"                             channels   = 4-7\n"
"                             name       = 4=CS#\n"
"                             name       = 5=CLK\n"
"                             samplerate = 20M   # 10x the SPI clock\n"
"                             trigger    = CS#=F\n"
"                             timeout    = 0\n"
"                             format     = vcd\n"
"                             output     = spi.vcd\n"
"\n"
"OTHER\n"
"      --res-dir PATH     directory containing res/ (device firmware) and demo/.\n"
"                         Found automatically beside the executable (release\n"
"                         archives) and for installed and in-tree builds;\n"
"                         needed only if those files were moved. Also\n"
"                         settable with $DSLOGIC_CLI_RES_DIR.\n"
"  -v, --verbose          print progress and driver messages to stderr\n"
"  -h, --help             show this help\n"
"\n"
"DEMO DEVICE (--demo)\n"
"  For trying the tool and testing parsers without hardware. It replays a fixed\n"
"  16-channel recording: always 131072 samples at 25 MHz, whatever -n or -c\n"
"  say (-c only picks the columns). Channels 0, 1, 5, 9, 12-15 are pre-named\n"
"  SDA, SCL, UART, CAN-FD, CLK, CS#, MOSI, MISO; --name overrides them. Omit\n"
"  -r or use -r 25M (other rates exit with status 1); --threshold,\n"
"  --trigger and --mode have no effect.\n"
"\n"
"EXAMPLES\n"
"  dslogic-cli --list\n"
"  dslogic-cli -d 1 --rates\n"
"  dslogic-cli -c 0-7 -r 10M -n 1M --threshold 1.6 -o capture.csv\n"
"  dslogic-cli -c 0-3 -r 400M -n 10M -o fast.csv   (buffer mode)\n"
"  dslogic-cli -c 0,1 --name \"0=SCL,1=SDA\" -r 4M -n 2M -t \"SDA=F,SCL=1\" \\\n"
"              --trigger-pos 10 -T 60 -f vcd -o i2c.vcd\n"
"  dslogic-cli --demo -c 0-3 -o - | head\n",
    f);
}

/* ---------------------------------------------------------------- */
int main(int argc, char **argv)
{
    struct options opts;
    int ret = 1, c;

    /* defaults */
    memset(&opts, 0, sizeof(opts));
    opts.timeout = 30;
    snprintf(opts.format, sizeof(opts.format), "%s", "csv");
    snprintf(opts.mode, sizeof(opts.mode), "%s", "auto");
    snprintf(opts.output, sizeof(opts.output), "%s", "-");

    /*
     * Load a config file first (if any), so explicit command-line options
     * override it regardless of their position on the line.
     */
    const char *cfg = find_config_arg(argc, argv);
    if (cfg && load_config(&opts, cfg) != 0)
        return 1;

    enum { O_DEMO = 1000, O_TRIGPOS, O_RESDIR, O_THRESHOLD, O_NAME, O_RATES, O_MODE };
    static const struct option longopts[] = {
        {"config",      required_argument, 0, 'C'},
        {"list",        no_argument,       0, 'l'},
        {"device",      required_argument, 0, 'd'},
        {"rates",       no_argument,       0, O_RATES},
        {"mode",        required_argument, 0, O_MODE},
        {"demo",        no_argument,       0, O_DEMO},
        {"channels",    required_argument, 0, 'c'},
        {"name",        required_argument, 0, O_NAME},
        {"samplerate",  required_argument, 0, 'r'},
        {"samples",     required_argument, 0, 'n'},
        {"threshold",   required_argument, 0, O_THRESHOLD},
        {"trigger",     required_argument, 0, 't'},
        {"trigger-pos", required_argument, 0, O_TRIGPOS},
        {"timeout",     required_argument, 0, 'T'},
        {"format",      required_argument, 0, 'f'},
        {"output",      required_argument, 0, 'o'},
        {"res-dir",     required_argument, 0, O_RESDIR},
        {"verbose",     no_argument,       0, 'v'},
        {"help",        no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    while ((c = getopt_long(argc, argv, "C:ld:c:r:n:t:T:f:o:vh",
                            longopts, NULL)) != -1) {
        int rc = 0;
        switch (c) {
        case 'C': break; /* already handled by find_config_arg() */
        case 'l': rc = set_opt(&opts, "list", NULL); break;
        case 'd': rc = set_opt(&opts, "device", optarg); break;
        case O_DEMO: rc = set_opt(&opts, "demo", NULL); break;
        case O_RATES: rc = set_opt(&opts, "rates", NULL); break;
        case O_MODE: rc = set_opt(&opts, "mode", optarg); break;
        case 'c': rc = set_opt(&opts, "channels", optarg); break;
        case O_NAME: rc = set_opt(&opts, "name", optarg); break;
        case 'r': rc = set_opt(&opts, "samplerate", optarg); break;
        case 'n': rc = set_opt(&opts, "samples", optarg); break;
        case O_THRESHOLD: rc = set_opt(&opts, "threshold", optarg); break;
        case 't': rc = set_opt(&opts, "trigger", optarg); break;
        case O_TRIGPOS: rc = set_opt(&opts, "trigger-pos", optarg); break;
        case 'T': rc = set_opt(&opts, "timeout", optarg); break;
        case 'f': rc = set_opt(&opts, "format", optarg); break;
        case 'o': rc = set_opt(&opts, "output", optarg); break;
        case O_RESDIR: rc = set_opt(&opts, "res-dir", optarg); break;
        case 'v': rc = set_opt(&opts, "verbose", NULL); break;
        case 'h': usage(stdout); return 0;
        default:
            fprintf(stderr, "Run 'dslogic-cli --help' for usage.\n");
            return 1;
        }
        if (rc != 0)
            return 1;
    }

    /* materialize the resolved options for the rest of main() */
    int opt_list = opts.list, opt_demo = opts.demo, opt_device = opts.device;
    int opt_verbose = opts.verbose, opt_timeout = opts.timeout;
    int opt_trigpos = opts.trigpos;
    const char *opt_channels = opts.have_channels ? opts.channels : NULL;
    const char *opt_trigger  = opts.have_trigger  ? opts.trigger  : NULL;
    const char *opt_format   = opts.format;
    const char *opt_output   = opts.output;
    const char *opt_resdir   = opts.have_resdir ? opts.resdir : NULL;
    uint64_t opt_samplerate  = opts.have_samplerate ? opts.samplerate : 0;
    uint64_t opt_samples     = opts.have_samples ? opts.samples : 0;
    int opt_have_threshold   = opts.have_threshold;
    double opt_threshold     = opts.threshold;
    g_verbose = opt_verbose;

    if (strcmp(opt_format, "csv") && strcmp(opt_format, "vcd")) {
        fprintf(stderr, "dslogic-cli: format must be csv or vcd\n");
        return 1;
    }

    /* ---- init library ---- */
    const char *base = resolve_res_dir(opt_resdir, argv[0]);
    char fwdir[600];
    snprintf(fwdir, sizeof(fwdir), "%s/res", base);
    /* Library chatter only with -v; its errors are always shown. */
    ds_log_level(opt_verbose ? XLOG_LEVEL_INFO : XLOG_LEVEL_ERR);
    if (ds_lib_init() != SR_OK) {
        fprintf(stderr, "dslogic-cli: ds_lib_init failed\n");
        return 1;
    }
    ds_set_firmware_resource_dir(fwdir); /* <base>/res holds .fw/.bin */
    ds_set_user_data_dir(base);          /* demo driver reads <base>/demo/... */
    ds_set_event_callback(on_event);
    ds_set_datafeed_callback(on_data);
    if (opt_verbose) {
        fprintf(stderr, "dslogic-cli: firmware dir = %s\n", fwdir);
        fprintf(stderr, "dslogic-cli: user data dir = %s\n", base);
    }

    /* ---- enumerate devices ---- */
    struct ds_device_base_info *list = NULL;
    int count = 0;
    if (ds_get_device_list(&list, &count) != SR_OK) {
        fprintf(stderr, "dslogic-cli: failed to enumerate devices\n");
        goto out_exit;
    }

    /*
     * The library always registers its built-in demo device alongside real
     * hardware. Show and select only one kind: real devices normally, the demo
     * device only with --demo. Device indexes count within that filtered list.
     */
    int *avail = g_new0(int, count > 0 ? count : 1);
    int navail = 0;
    for (int i = 0; i < count; i++) {
        int is_demo = (list[i].dev_type == DEV_TYPE_DEMO);
        int is_file = (list[i].dev_type == DEV_TYPE_FILELOG);
        if (opt_demo ? is_demo : (!is_demo && !is_file))
            avail[navail++] = i;
    }

    if (opt_list) {
        printf("Detected %d %s device(s):\n", navail,
               opt_demo ? "demo" : "hardware");
        for (int i = 0; i < navail; i++)
            printf("  [%d] %s\n", i, list[avail[i]].name);
        if (navail == 0)
            printf("  (none)\n");
        ret = 0;
        goto out_free_list;
    }

    if (navail == 0) {
        if (opt_demo)
            fprintf(stderr, "dslogic-cli: no demo device available\n");
        else
            fprintf(stderr, "dslogic-cli: no DSLogic device found (check the "
                    "USB connection and permissions; use --demo to test "
                    "without hardware)\n");
        goto out_free_list;
    }
    if (opt_device < 0 || opt_device >= navail) {
        fprintf(stderr, "dslogic-cli: device index %d out of range (0..%d); "
                "run with --list\n", opt_device, navail - 1);
        goto out_free_list;
    }
    int sel = avail[opt_device];

    if (ds_active_device(list[sel].handle) != SR_OK) {
        fprintf(stderr, "dslogic-cli: failed to activate device %d\n", opt_device);
        goto out_free_list;
    }
    if (opt_verbose)
        fprintf(stderr, "dslogic-cli: using device [%d] %s\n",
                opt_device, list[sel].name);

    if (ds_get_actived_device_mode() != LOGIC) {
        fprintf(stderr, "dslogic-cli: device is not in LOGIC mode "
                "(this tool only captures digital logic)\n");
        goto out_release;
    }

    /*
     * Capture mode. Each DSLogic offers stream modes (samples flow to the host
     * as they are taken, no length limit) and buffer modes (samples fill
     * on-board memory first, allowing higher rates). Each mode fixes which
     * channels exist, how many may be enabled and the samplerates on offer.
     * Enumerate them, then pick the first that fits the request: stream
     * modes before buffer modes, and within each, the most channels first.
     */
    struct cap_mode modes[CAP_MODE_MAX];
    int nmodes = 0;
    if (opt_demo) {
        if (strcmp(opts.mode, "auto"))
            fprintf(stderr, "dslogic-cli: note: the demo device has no "
                    "capture modes; --mode is ignored\n");
    } else {
        nmodes = cap_mode_collect(modes, CAP_MODE_MAX);
    }

    if (opts.rates) {
        printf("[%d] %s\n", opt_device, list[sel].name);
        if (nmodes == 0) {
            GSList *chl = ds_get_actived_device_channels();
            printf("  channels: %d (0-%d)\n", (int)g_slist_length(chl),
                   (int)g_slist_length(chl) - 1);
            printf("  samplerates:");
            print_rates(stdout);
            printf("\n");
        } else {
            int maxnum = 0;
            uint64_t all[CAP_MODE_MAX * CAP_MODE_RATES];
            int nall = 0;
            for (int i = 0; i < nmodes; i++) {
                if (modes[i].num > maxnum)
                    maxnum = modes[i].num;
                for (int r = 0; r < modes[i].nrates; r++) {
                    int dup = 0;
                    for (int k = 0; k < nall; k++)
                        if (all[k] == modes[i].rates[r])
                            dup = 1;
                    if (!dup)
                        all[nall++] = modes[i].rates[r];
                }
            }
            for (int i = 1; i < nall; i++)          /* sort ascending */
                for (int k = i; k > 0 && all[k - 1] > all[k]; k--) {
                    uint64_t t = all[k]; all[k] = all[k - 1]; all[k - 1] = t;
                }
            printf("  channels: %d (0-%d)\n", maxnum, maxnum - 1);
            printf("  samplerates:");
            for (int i = 0; i < nall; i++) {
                char b[32];
                fmt_rate(all[i], b, sizeof(b));
                printf(" %s", b);
            }
            printf("\n  capture modes (--mode auto uses the first that fits "
                   "-c, -r and -n):\n");
            cap_mode_print(stdout, modes, nmodes, "    ");
        }
        ret = 0;
        goto out_release;
    }

    if (nmodes > 0) {
        int maxnum = 0, nsel = 0, maxidx = -1, chosen = -1;
        uint8_t want[CAP_MAX_CHANNELS];
        uint64_t want_samples = opt_samples;
        char why[128];

        for (int i = 0; i < nmodes; i++)
            if (modes[i].num > maxnum)
                maxnum = modes[i].num;
        if (maxnum > CAP_MAX_CHANNELS)
            maxnum = CAP_MAX_CHANNELS;
        if (opt_channels) {
            if (parse_channels(opt_channels, want, maxnum) < 0) {
                fprintf(stderr, "dslogic-cli: bad --channels spec '%s' (use "
                        "indexes and ranges like 0,2,4-7; this device has "
                        "channels 0-%d)\n", opt_channels, maxnum - 1);
                goto out_release;
            }
        } else {
            memset(want, 0, sizeof(want));
            memset(want, 1, (size_t)maxnum);    /* all channels */
        }
        for (int i = 0; i < maxnum; i++)
            if (want[i]) {
                nsel++;
                maxidx = i;
            }
        if (!want_samples) {
            GVariant *gv = NULL;
            if (ds_get_actived_device_config(NULL, NULL, SR_CONF_LIMIT_SAMPLES,
                                             &gv) == SR_OK && gv) {
                want_samples = g_variant_get_uint64(gv);
                g_variant_unref(gv);
            }
        }

        chosen = cap_mode_choose(modes, nmodes, opts.mode, nsel, maxidx,
                                 opt_samplerate, want_samples);

        if (chosen < 0) {
            char r[32] = "", n[32];
            if (opt_samplerate)
                fmt_rate(opt_samplerate, r, sizeof(r));
            fmt_rate(want_samples, n, sizeof(n));
            int restricted = strcmp(opts.mode, "auto") != 0;
            fprintf(stderr, "dslogic-cli: no %s%scapture mode of this device "
                    "can record %d channel(s) (highest %d)%s%s for %s "
                    "samples:\n",
                    restricted ? opts.mode : "", restricted ? " " : "",
                    nsel, maxidx, *r ? " at " : "", r, n);
            for (int i = 0; i < nmodes; i++) {
                cap_mode_print(stderr, &modes[i], 1, "  ");
                const char *u = cap_mode_unfit(&modes[i], nsel, maxidx,
                                               opt_samplerate, want_samples,
                                               why, sizeof(why));
                if (u)
                    fprintf(stderr, "      -> %s\n", u);
                else
                    fprintf(stderr, "      -> fits, but --mode %s excludes "
                            "it\n", opts.mode);
            }
            fprintf(stderr, "Use fewer or lower-numbered channels (-c), a "
                    "listed rate (-r) or fewer samples (-n).\n");
            goto out_release;
        }
        if (cap_mode_apply(&modes[chosen]) != 0) {
            fprintf(stderr, "dslogic-cli: failed to select %s mode '%s'\n",
                    cap_mode_op_name(modes[chosen].op), modes[chosen].descr);
            goto out_release;
        }
        /*
         * In buffer mode the driver truncates the sample count to a multiple
         * of 1024; round up first so the capture has at least N samples, as
         * stream mode does, while it still fits in memory.
         */
        if (modes[chosen].op == LO_OP_BUFFER) {
            uint64_t up = (want_samples + 1023) & ~(uint64_t)1023;
            if (up != want_samples && up <= modes[chosen].mem / nsel)
                opt_samples = up;
        }
        if (opt_verbose)
            fprintf(stderr, "dslogic-cli: using %s mode: %s\n",
                    cap_mode_op_name(modes[chosen].op), modes[chosen].descr);
    }

    /* ---- apply channel names (updates ch->name on the device) ---- */
    for (int i = 0; i < CAP_MAX_CHANNELS; i++) {
        if (opts.name_set[i])
            ds_set_device_channel_name(i, opts.names[i]);
    }

    /* ---- channel selection ---- */
    GSList *channels = ds_get_actived_device_channels();
    int total_ch = g_slist_length(channels);
    if (total_ch <= 0) {
        fprintf(stderr, "dslogic-cli: device reports no channels\n");
        goto out_release;
    }
    if (total_ch > CAP_MAX_CHANNELS)
        total_ch = CAP_MAX_CHANNELS;

    uint8_t enmask[CAP_MAX_CHANNELS];
    if (opt_channels) {
        int n = parse_channels(opt_channels, enmask, total_ch);
        if (n < 0) {
            fprintf(stderr, "dslogic-cli: bad --channels spec '%s' (use "
                    "indexes and ranges like 0,2,4-7; this device has "
                    "channels 0-%d)\n", opt_channels, total_ch - 1);
            goto out_release;
        }
    } else {
        memset(enmask, 1, sizeof(enmask));  /* all channels */
    }

    /* Apply enable/disable to every channel. */
    for (GSList *l = channels; l; l = l->next) {
        const struct sr_channel *ch = l->data;
        if (ch->index >= CAP_MAX_CHANNELS)
            continue;
        ds_enable_device_channel_index(ch->index, enmask[ch->index] ? 1 : 0);
    }

    /* ---- acquisition config ---- */
    if (opt_samplerate && check_samplerate(opt_samplerate) != 0)
        goto out_release;
    if (opt_demo && opt_samples)
        fprintf(stderr, "dslogic-cli: note: the demo device replays a fixed "
                "recording; --samples is ignored\n");
    if (opt_samplerate)
        ds_set_actived_device_config(NULL, NULL, SR_CONF_SAMPLERATE,
                                     g_variant_new_uint64(opt_samplerate));
    if (opt_samples)
        ds_set_actived_device_config(NULL, NULL, SR_CONF_LIMIT_SAMPLES,
                                     g_variant_new_uint64(opt_samples));
    /* Always program the threshold (default 1.0 V) so runs are repeatable. */
    if (!opt_demo)
        ds_set_actived_device_config(NULL, NULL, SR_CONF_VTH,
                g_variant_new_double(opt_have_threshold ? opt_threshold : 1.0));

    /* ---- trigger config ---- */
    g_want_trigger = opt_trigger != NULL;
    if (opt_trigger) {
        /* Effective channel names by hardware index, for name-based triggers. */
        char effnames[CAP_MAX_CHANNELS][CAP_NAME_LEN];
        memset(effnames, 0, sizeof(effnames));
        for (GSList *l = channels; l; l = l->next) {
            const struct sr_channel *ch = l->data;
            if (ch->index < CAP_MAX_CHANNELS && ch->name && *ch->name)
                snprintf(effnames[ch->index], CAP_NAME_LEN, "%s", ch->name);
        }
        int tr = trigger_parse_simple(opt_trigger, opt_trigpos,
                                      effnames, CAP_MAX_CHANNELS);
        if (tr < 0)
            goto out_release;
        if (opt_verbose)
            fprintf(stderr, "dslogic-cli: trigger %s\n",
                    tr ? "enabled" : "(no active condition)");
    }

    /*
     * Snapshot the final enabled-channel set, in ascending hardware-index
     * order, into g_cap. This is the column order of the LA_CROSS_DATA stream.
     */
    g_cap.num_channels = 0;
    for (GSList *l = channels; l; l = l->next) {
        const struct sr_channel *ch = l->data;
        if (!ch->enabled)
            continue;
        if (g_cap.num_channels >= CAP_MAX_CHANNELS)
            break;
        int col = g_cap.num_channels++;
        g_cap.ch_index[col] = ch->index;
        if (ch->name && *ch->name)
            snprintf(g_cap.ch_name[col], CAP_NAME_LEN, "%s", ch->name);
        else
            snprintf(g_cap.ch_name[col], CAP_NAME_LEN, "D%d", ch->index);
    }
    if (g_cap.num_channels == 0) {
        fprintf(stderr, "dslogic-cli: no channels enabled\n");
        goto out_release;
    }

    /* read back the effective samplerate for output metadata */
    GVariant *gv = NULL;
    if (ds_get_actived_device_config(NULL, NULL, SR_CONF_SAMPLERATE, &gv)
            == SR_OK && gv) {
        g_cap.samplerate = g_variant_get_uint64(gv);
        g_variant_unref(gv);
    }

    /* ---- run capture ---- */
    g_collect_done = g_collect_error = 0;
    if (ds_start_collect() != SR_OK) {
        fprintf(stderr, "dslogic-cli: failed to start capture\n");
        goto out_release;
    }
    if (opt_verbose)
        fprintf(stderr, "dslogic-cli: capturing %llu samples on %d channel(s)"
                " @ %llu Hz...\n",
                (unsigned long long)opt_samples, g_cap.num_channels,
                (unsigned long long)g_cap.samplerate);

    /* Wait for completion, honoring the timeout and Ctrl-C. */
    int timed_out = 0;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    {
        long waited_us = 0;
        const long step_us = 20000; /* 20 ms */
        long limit_us = (long)opt_timeout * 1000000L;
        while (!g_collect_done) {
            usleep(step_us);
            waited_us += step_us;
            if (g_interrupted) {
                fprintf(stderr, "dslogic-cli: interrupted; stopping and "
                        "writing what was recorded\n");
                ds_stop_collect();
                break;
            }
            if (opt_timeout > 0 && waited_us >= limit_us) {
                fprintf(stderr, "dslogic-cli: timeout after %d s; stopping and "
                        "writing what was recorded\n", opt_timeout);
                timed_out = 1;
                ds_stop_collect();
                break;
            }
        }
        /* make sure the collect thread has fully wound down */
        if (ds_is_collecting())
            ds_stop_collect();
    }

    if (g_collect_error) {
        fprintf(stderr, "dslogic-cli: capture ended with an error\n");
        goto out_release;
    }

    /* total samples actually captured from buffered bytes */
    if (g_cap.num_channels > 0)
        g_cap.sample_count =
            (g_cap.len * 8ULL) / (uint64_t)g_cap.num_channels;
    if (opt_verbose)
        fprintf(stderr, "dslogic-cli: captured %llu samples (%llu bytes)\n",
                (unsigned long long)g_cap.sample_count,
                (unsigned long long)g_cap.len);

    /* ---- write output ---- */
    {
        FILE *f = stdout;
        if (strcmp(opt_output, "-") != 0) {
            f = fopen(opt_output, "wb");
            if (!f) {
                fprintf(stderr, "dslogic-cli: cannot open '%s': %s\n",
                        opt_output, strerror(errno));
                goto out_release;
            }
        }
        int werr = (strcmp(opt_format, "vcd") == 0)
                       ? dsl_write_vcd(&g_cap, f)
                       : dsl_write_csv(&g_cap, f);
        if (f != stdout)
            fclose(f);
        if (werr) {
            fprintf(stderr, "dslogic-cli: error writing output\n");
            goto out_release;
        }
    }

    ret = g_interrupted ? 130 : timed_out ? 2 : 0;

out_release:
    ds_release_actived_device();
out_free_list:
    g_free(avail);
    free(list);
out_exit:
    cap_free(&g_cap);
    ds_lib_exit();
    return ret;
}
