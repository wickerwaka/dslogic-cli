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
 * dsl-capture: headless logic-analyzer capture for DreamSourceLab DSLogic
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
#include <glib.h>

#include "../libsigrok4DSL/libsigrok.h"
#include "output.h"
#include "trigger_parse.h"

/* ---- global capture state shared with the datafeed callback ---- */
static capture_t g_cap;
static volatile int g_collect_done;   /* set by event callback */
static volatile int g_collect_error;
static int g_verbose;

/*
 * All command-line / config-file options live here so a single set_opt() can be
 * fed by both getopt and the config-file parser. The have_* flags mark options
 * that were explicitly set (so a config value isn't clobbered by an unset CLI
 * default, and so device defaults are kept when an option is absent).
 */
struct options {
    int list, demo, device, verbose, timeout, trigpos;
    int have_samplerate; uint64_t samplerate;
    int have_samples;    uint64_t samples;
    int have_threshold;  double   threshold;
    int have_channels;   char channels[256];
    int have_trigger;    char trigger[512];
    char format[8];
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
        fprintf(stderr, "dsl-capture: event %d\n", event);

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
            fprintf(stderr, "dsl-capture: unsupported logic format %d\n",
                    logic->format);
            g_collect_error = 1;
            return;
        }
        if (cap_append(&g_cap, logic->data, logic->length) != 0) {
            fprintf(stderr, "dsl-capture: out of memory buffering samples\n");
            g_collect_error = 1;
        }
        break;
    }
    case SR_DF_TRIGGER: {
        const struct ds_trigger_pos *tp = packet->payload;
        if (tp && (tp->status & 0x01)) {
            g_cap.has_trigger = 1;
            g_cap.trig_pos = tp->real_pos;
        }
        break;
    }
    case SR_DF_OVERFLOW:
        fprintf(stderr, "dsl-capture: warning: data overflow\n");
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
    if (*end != '\0')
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
/* resource dir resolution                                           */
/* ---------------------------------------------------------------- */
/*
 * Resolve the resource *base* directory. This base contains both the
 * firmware/bitstream files (in <base>/res, used as DS_RES_PATH) and the demo
 * sample data (in <base>/demo, used as DS_USR_PATH by the demo driver).
 */
static const char *resolve_res_dir(const char *opt)
{
    static char path[512];
    const char *env;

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
            fprintf(stderr, "dsl-capture: bad name spec (need IDX=NAME): '%s'\n",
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
            fprintf(stderr, "dsl-capture: bad channel index in name spec: '%s'\n",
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
            fprintf(stderr, "dsl-capture: bad samplerate: '%s'\n", val ? val : "");
            return -1;
        }
        o->have_samplerate = 1;
    } else if (!strcmp(key, "samples")) {
        if (!val || parse_si(val, &o->samples)) {
            fprintf(stderr, "dsl-capture: bad samples: '%s'\n", val ? val : "");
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
        fprintf(stderr, "dsl-capture: unknown option '%s'\n", key);
        return -1;
    }
    return 0;

badbool:
    fprintf(stderr, "dsl-capture: option '%s' wants a boolean, got '%s'\n",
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
        fprintf(stderr, "dsl-capture: cannot open config '%s': %s\n",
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
            fprintf(stderr, "dsl-capture: %s:%d: expected key=value\n",
                    path, lineno);
            rc = -1;
            break;
        }
        *eq = '\0';
        key = trim(s);
        val = trim(eq + 1);
        if (!strcmp(key, "config")) {
            fprintf(stderr, "dsl-capture: %s:%d: nested 'config' ignored\n",
                    path, lineno);
            continue;
        }
        if (set_opt(o, key, val) != 0) {
            fprintf(stderr, "dsl-capture: %s:%d: bad option\n", path, lineno);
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
    fprintf(f,
"Usage: dsl-capture [options]\n"
"\n"
"Headless logic capture for DreamSourceLab DSLogic devices.\n"
"\n"
"  -C, --config FILE      read options from a config file (key = value lines)\n"
"  -l, --list             list detected devices and exit\n"
"  -d, --device N         device index to use (default 0)\n"
"      --demo             use the built-in demo driver (no hardware)\n"
"  -c, --channels SPEC    channels to enable, e.g. 0,1,2-7 (default: all)\n"
"      --name SPEC        name channels, e.g. \"0=SCL,1=SDA,5=UART/TX\"\n"
"                         (repeatable; names may contain '/' and '#')\n"
"  -r, --samplerate RATE  sample rate, e.g. 1M, 16M, 100k (default: device)\n"
"  -n, --samples N        number of samples to capture, e.g. 1M\n"
"      --threshold VOLTS  input threshold voltage (DSLogic VTH)\n"
"  -t, --trigger SPEC     simple trigger, e.g. \"ch0=R,ch3=1\" or by name \"SCL=R\"\n"
"                         conditions: R/F (edge) 1/0 (level) E (either) X (none)\n"
"      --trigger-pos PCT  pre-trigger position percent 0-100 (default 0)\n"
"  -T, --timeout SEC      max seconds to wait for capture (default 30; 0=forever)\n"
"  -f, --format FMT       output format: csv or vcd (default csv)\n"
"  -o, --output FILE      output file ('-' = stdout, the default)\n"
"      --res-dir PATH     firmware/bitstream resource dir\n"
"  -v, --verbose          print progress to stderr\n"
"  -h, --help             show this help\n"
"\n"
"Config-file keys match the long option names (without '--'); 'name' may appear\n"
"multiple times. Command-line options override the config file.\n");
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
    snprintf(opts.output, sizeof(opts.output), "%s", "-");

    /*
     * Load a config file first (if any), so explicit command-line options
     * override it regardless of their position on the line.
     */
    const char *cfg = find_config_arg(argc, argv);
    if (cfg && load_config(&opts, cfg) != 0)
        return 1;

    enum { O_DEMO = 1000, O_TRIGPOS, O_RESDIR, O_THRESHOLD, O_NAME };
    static const struct option longopts[] = {
        {"config",      required_argument, 0, 'C'},
        {"list",        no_argument,       0, 'l'},
        {"device",      required_argument, 0, 'd'},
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
        default: usage(stderr); return 1;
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
        fprintf(stderr, "dsl-capture: format must be csv or vcd\n");
        return 1;
    }

    /* ---- init library ---- */
    const char *base = resolve_res_dir(opt_resdir);
    char fwdir[600];
    snprintf(fwdir, sizeof(fwdir), "%s/res", base);
    if (ds_lib_init() != SR_OK) {
        fprintf(stderr, "dsl-capture: ds_lib_init failed\n");
        return 1;
    }
    ds_set_firmware_resource_dir(fwdir); /* <base>/res holds .fw/.bin */
    ds_set_user_data_dir(base);          /* demo driver reads <base>/demo/... */
    ds_set_event_callback(on_event);
    ds_set_datafeed_callback(on_data);
    if (opt_verbose) {
        fprintf(stderr, "dsl-capture: firmware dir = %s\n", fwdir);
        fprintf(stderr, "dsl-capture: user data dir = %s\n", base);
    }

    /* ---- enumerate devices ---- */
    struct ds_device_base_info *list = NULL;
    int count = 0;
    if (ds_get_device_list(&list, &count) != SR_OK) {
        fprintf(stderr, "dsl-capture: failed to enumerate devices\n");
        goto out_exit;
    }

    if (opt_list) {
        printf("Detected %d device(s):\n", count);
        for (int i = 0; i < count; i++)
            printf("  [%d] %s\n", i, list[i].name);
        if (count == 0)
            printf("  (none)\n");
        ret = 0;
        goto out_free_list;
    }

    if (count == 0) {
        fprintf(stderr, "dsl-capture: no devices found "
                "(use --demo to test without hardware)\n");
        goto out_free_list;
    }

    /*
     * Device selection. The demo virtual device is normally the last entry; for
     * --demo prefer the device whose name contains "demo", else fall back to
     * the requested index.
     */
    int sel = opt_device;
    if (opt_demo) {
        sel = -1;
        for (int i = 0; i < count; i++) {
            char nm[160];
            int j;
            for (j = 0; list[i].name[j] && j < 159; j++)
                nm[j] = (char)tolower((unsigned char)list[i].name[j]);
            nm[j] = '\0';
            if (strstr(nm, "demo")) { sel = i; break; }
        }
        if (sel < 0) {
            fprintf(stderr, "dsl-capture: no demo device available\n");
            goto out_free_list;
        }
    }
    if (sel < 0 || sel >= count) {
        fprintf(stderr, "dsl-capture: device index %d out of range (0..%d)\n",
                sel, count - 1);
        goto out_free_list;
    }

    if (ds_active_device(list[sel].handle) != SR_OK) {
        fprintf(stderr, "dsl-capture: failed to activate device %d\n", sel);
        goto out_free_list;
    }
    if (opt_verbose)
        fprintf(stderr, "dsl-capture: using device [%d] %s\n",
                sel, list[sel].name);

    if (ds_get_actived_device_mode() != LOGIC) {
        fprintf(stderr, "dsl-capture: device is not in LOGIC mode "
                "(this tool only captures digital logic)\n");
        goto out_release;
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
        fprintf(stderr, "dsl-capture: device reports no channels\n");
        goto out_release;
    }
    if (total_ch > CAP_MAX_CHANNELS)
        total_ch = CAP_MAX_CHANNELS;

    uint8_t enmask[CAP_MAX_CHANNELS];
    if (opt_channels) {
        int n = parse_channels(opt_channels, enmask, total_ch);
        if (n < 0) {
            fprintf(stderr, "dsl-capture: bad --channels spec '%s'\n",
                    opt_channels);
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
    if (opt_samplerate)
        ds_set_actived_device_config(NULL, NULL, SR_CONF_SAMPLERATE,
                                     g_variant_new_uint64(opt_samplerate));
    if (opt_samples)
        ds_set_actived_device_config(NULL, NULL, SR_CONF_LIMIT_SAMPLES,
                                     g_variant_new_uint64(opt_samples));
    if (opt_have_threshold)
        ds_set_actived_device_config(NULL, NULL, SR_CONF_VTH,
                                     g_variant_new_double(opt_threshold));

    /* ---- trigger config ---- */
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
            fprintf(stderr, "dsl-capture: trigger %s\n",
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
        fprintf(stderr, "dsl-capture: no channels enabled\n");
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
        fprintf(stderr, "dsl-capture: failed to start capture\n");
        goto out_release;
    }
    if (opt_verbose)
        fprintf(stderr, "dsl-capture: capturing %llu samples on %d channel(s)"
                " @ %llu Hz...\n",
                (unsigned long long)opt_samples, g_cap.num_channels,
                (unsigned long long)g_cap.samplerate);

    /* Wait for completion, honoring the timeout. */
    {
        long waited_us = 0;
        const long step_us = 20000; /* 20 ms */
        long limit_us = (long)opt_timeout * 1000000L;
        while (!g_collect_done) {
            usleep(step_us);
            waited_us += step_us;
            if (opt_timeout > 0 && waited_us >= limit_us) {
                fprintf(stderr, "dsl-capture: timeout after %d s; stopping\n",
                        opt_timeout);
                ds_stop_collect();
                break;
            }
        }
        /* make sure the collect thread has fully wound down */
        if (ds_is_collecting())
            ds_stop_collect();
    }

    if (g_collect_error) {
        fprintf(stderr, "dsl-capture: capture ended with an error\n");
        goto out_release;
    }

    /* total samples actually captured from buffered bytes */
    if (g_cap.num_channels > 0)
        g_cap.sample_count =
            (g_cap.len * 8ULL) / (uint64_t)g_cap.num_channels;
    if (opt_verbose)
        fprintf(stderr, "dsl-capture: captured %llu samples (%llu bytes)\n",
                (unsigned long long)g_cap.sample_count,
                (unsigned long long)g_cap.len);

    /* ---- write output ---- */
    {
        FILE *f = stdout;
        if (strcmp(opt_output, "-") != 0) {
            f = fopen(opt_output, "wb");
            if (!f) {
                fprintf(stderr, "dsl-capture: cannot open '%s': %s\n",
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
            fprintf(stderr, "dsl-capture: error writing output\n");
            goto out_release;
        }
    }

    ret = 0;

out_release:
    ds_release_actived_device();
out_free_list:
    free(list);
out_exit:
    cap_free(&g_cap);
    ds_lib_exit();
    return ret;
}
