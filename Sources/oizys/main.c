#include "oizys.h"
#include "oizys_capture.h"
#include "oizys_profile.h"
#include "supervisor.h"
#include "terminal.h"

#include <CoreGraphics/CoreGraphics.h>

#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define OIZYS_HEADS 2
#define OIZYS_HEAD_W 1920
#define OIZYS_HEAD_H 1080

static void sleep_seconds(double seconds) {
    struct timespec request = {(time_t)seconds, (long)((seconds - (long)seconds) * 1e9)};
    nanosleep(&request, NULL);
}

static void ensure_logs_dir(void) {
    if (OIZYS_DIAGNOSTICS) mkdir("logs", 0700);
}

static int has_flag(int argc, char **argv, const char *flag) {
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], flag) == 0) {
            return 1;
        }
    }
    return 0;
}

/* `--seconds N` or `--seconds=N`; `fallback` when absent or unparsable. */
static int seconds_argument(int argc, char **argv, int fallback) {
    for (int i = 0; i < argc; i++) {
        if (strncmp(argv[i], "--seconds=", 10) == 0) {
            int value = atoi(argv[i] + 10);
            return value > 0 ? value : fallback;
        }
        if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
            int value = atoi(argv[i + 1]);
            return value > 0 ? value : fallback;
        }
    }
    return fallback;
}

/*
 * JSON string body. USB descriptors and settings can contain user-controlled text.
 */
static void json_puts(FILE *file, const char *value) {
    fputc('"', file);
    for (const unsigned char *p = (const unsigned char *)(value ? value : ""); *p; p++) {
        switch (*p) {
        case '"': fputs("\\\"", file); break;
        case '\\': fputs("\\\\", file); break;
        case '\n': fputs("\\n", file); break;
        case '\r': fputs("\\r", file); break;
        case '\t': fputs("\\t", file); break;
        default:
            if (*p < 0x20 || *p == 0x7f) {
                fprintf(file, "\\u%04x", *p);
            } else {
                fputc(*p, file);
            }
        }
    }
    fputc('"', file);
}

static const char *json_bool(int value) {
    return value ? "true" : "false";
}

static void iso8601_now(char *out, size_t capacity) {
    time_t now = time(NULL);
    struct tm utc;
    gmtime_r(&now, &utc);
    strftime(out, capacity, "%Y-%m-%dT%H:%M:%SZ", &utc);
}

static void print_usage(void) {
    puts("oizys tui                  interactive monitor/settings controls (also the terminal default)\n"
         "oizys monitors             list all online monitors without creating displays\n"
         "oizys monitor <id> modes | mode <index> | position <x> <y> | mirror <id|off>\n"
         "oizys service status|start|stop|restart|login-enable|login-disable|permissions\n"
         "oizys ports [--json]       every USB port's negotiated speed and power budget\n"
         "oizys ddc <action> [args] --display <id>   select a particular monitor\n");
    if (!OIZYS_DIAGNOSTICS) {
        puts("oizys build-info | probe | routes\n"
             "oizys config list [--json] | get <key> | set <key> <value> | reset\n"
             "oizys ddc list | caps | dump | get <code> | set <code> <value>\n"
             "oizys serve --takeover     foreground service (Ctrl-C stops it)\n"
             "Production has no developer GUI or test commands.");
        return;
    }
    puts("oizys — open-source DisplayLink Ridge driver (C)\n\n"
         "  oizys probe              identify the USB hub (read-only)\n"
         "  oizys routes             report configured heads and native I2C paths (read-only)\n"
         "  oizys ports [--json]     USB tree: negotiated vs declared link speed (read-only)\n"
         "  oizys calibrate show | run <file> | clear | selftest   display colour correction\n"
         "  oizys displays           two 1920x1080 virtual heads until Ctrl-C\n"
         "  oizys diagnose --takeover  authenticate both heads and read physical EDIDs\n"
         "  oizys patterns --takeover [--seconds N]  unique physical test patterns\n"
         "  oizys verify --takeover [--seconds N]  measured pattern proof -> logs/verify.json\n"
         "  oizys bench              encoder throughput on a synthetic surface\n"
         "  oizys profile            per-zone profile of a scanout sequence\n"
         "  oizys run --takeover [--stats | --profile]  forward two encoded desktops\n"
         "                           --stats: capture cadence/age; --profile: fine codec timing\n"
         "  oizys serve --takeover [--stats]  restart Oizys after faults or reconnects\n"
         "  oizys confirm            you looked at both panels and they were right\n\n"
         "  oizys config list [--json] | get <key> | set <key> <value> | reset | selftest\n"
         "  oizys ddc list | caps | dump | get <code> | set <code> <value>\n"
         "                           monitor menu over DDC/CI (needs a native display pipe)\n\n"
         "  overall_pass in logs/verify.json is only ever set by `oizys confirm`,\n"
         "  or by --confirmed on patterns/verify. Nothing this process can measure\n"
         "  distinguishes a faithfully encoded black frame from a broken encoder.\n\n"
         "  oizys stop-dlm | start-dlm");
}

static void cmd_probe(void) {
    OizysHub *hubs = calloc(OIZYS_MAX_HUBS, sizeof(*hubs));
    if (!hubs) {
        return;
    }
    int n = oizys_usb_probe(hubs, OIZYS_MAX_HUBS);
    if (n == 0) {
        puts("no DisplayLink device (vid 17e9) on USB");
    }
    for (int i = 0; i < n; i++) {
        oizys_hub_print(&hubs[i]);
    }
    free(hubs);
}

static int cmd_calibrate(int argc, char **argv) {
    const char *action = argc > 0 ? argv[0] : "show";
    if (strcmp(action, "selftest") == 0) {
        int failures = oizys_calibration_selftest();
        if (failures) {
            fprintf(stderr, "calibration self-test: %d check(s) failed\n", failures);
            return 1;
        }
        puts("calibration self-test passed");
        return 0;
    }
    if (strcmp(action, "show") == 0) {
        printf("%s\n\n", oizys_calibration_path());
        for (int head = 0; head < 2; head++) {
            OizysCalibration stored;
            printf("Head %d (%s):\n", head, head == 0 ? "left" : "right");
            if (oizys_calibration_load(head, &stored) == 0) {
                oizys_calibration_print(&stored, stdout);
            } else {
                puts("  no calibration; driven uncorrected");
            }
        }
        return 0;
    }
    if (strcmp(action, "run") == 0 && argc > 1) {
        return oizys_calibration_run(argv[1], stdout) == 0 ? 0 : 1;
    }
    if (strcmp(action, "clear") == 0) {
        int failed = oizys_calibration_clear() != 0;
        puts(failed ? "Could not clear the calibration." : "Calibration cleared; both heads run uncorrected.");
        return failed;
    }
    fputs("oizys calibrate show | run <readings.json> | clear | selftest\n", stderr);
    return 2;
}

static int cmd_ports(int json) {
    OizysPort *ports = calloc(OIZYS_MAX_PORTS, sizeof(*ports));
    if (!ports) {
        fputs("could not allocate USB port list\n", stderr);
        return 1;
    }
    int n = oizys_ports_scan(ports, OIZYS_MAX_PORTS);
    if (!json) {
        oizys_ports_print(ports, n, stdout);
    } else {
        fputs("{\"version\":1,\"ports\":[", stdout);
        for (int i = 0; i < n; i++) {
            const OizysPort *port = &ports[i];
            if (i) fputc(',', stdout);
            fprintf(stdout, "{\"depth\":%d,\"name\":", port->depth);
            json_puts(stdout, port->name);
            fputs(",\"vendor\":", stdout);
            json_puts(stdout, port->vendor);
            fprintf(stdout,
                    ",\"vid\":%u,\"pid\":%u,\"location_id\":%u,\"usb_version_bcd\":%u,"
                    "\"speed_code\":%d,\"link_bps\":%llu,\"capable_bps\":%llu,"
                    "\"sink_ma\":%u,\"port_limit_ma\":%u,\"verdict\":",
                    port->vid, port->pid, port->location_id, port->bcd_usb, port->speed_code,
                    (unsigned long long)port->link_bps,
                    (unsigned long long)oizys_port_capable_bps(port->bcd_usb),
                    port->sink_ma, port->port_limit_ma);
            const char *verdict = oizys_port_verdict(port);
            if (verdict) json_puts(stdout, verdict);
            else fputs("null", stdout);
            fputc('}', stdout);
        }
        fputs("]}\n", stdout);
    }
    free(ports);
    return 0;
}

static OizysVirtualDisplay *make_head(const char *name, uint32_t serial) {
    OizysVirtualDisplayDesc desc = {
        .name = name,
        .width = OIZYS_HEAD_W,
        .height = OIZYS_HEAD_H,
        .refresh_hz = 60,
        .vendor_id = 0x4d56,
        .product_id = 0x0108,
        .serial = serial,
        .mm_width = 478,
        .mm_height = 269,
    };
    return oizys_virtual_display_create(&desc);
}

/*
 * Both heads, on display units nobody else holds.
 *
 * With a Sidecar iPad attached the window server hands the second head the unit the iPad
 * already occupies, and ScreenCaptureKit then resolves that head's stream to the iPad: the
 * panel scans out the iPad's desktop, at 60 Hz of full-frame change, and no API reports
 * anything wrong. It will not, however, reuse a unit another virtual display is holding —
 * so a colliding pair kept open while a fresh pair is created walks the new heads onto free
 * units, and they keep those units once the old pair is released.
 */
/* Physical head indices driven over USB. An omitted head is disabled here; this does
   not switch a dock HDMI port to a native GPU connection. */
static int active_heads(int *out) {
    int count = 0;
    for (int head = 0; head < OIZYS_HEADS; head++) {
        if (oizys_config_head_active(head)) {
            out[count++] = head;
        }
    }
    return count;
}

static const char *HEAD_NAME[OIZYS_HEADS] = {"Oizys Left", "Oizys Right"};
static const uint32_t HEAD_SERIAL[OIZYS_HEADS] = {0x4d560001, 0x4d560002};
static const char *SPARE_NAME[OIZYS_HEADS] = {"Oizys Spare A", "Oizys Spare B"};
static const uint32_t SPARE_SERIAL[OIZYS_HEADS] = {0xdead0001, 0xdead0002};

/* Check before takeover so an impossible route does not blank the user's displays. */
static int check_native_route(void) {
    const OizysConfig *config = oizys_config();
    if (config->heads_native < 0) return 1;
    if (oizys_config_head_active(config->heads_native)) {
        fputs("heads.native overlaps heads.active; select distinct dock and native heads\n", stderr);
        return 0;
    }
    if (!oizys_ddc_native_display_id()) {
        fputs("cannot verify the native display requested by heads.native; leaving DisplayLink "
              "Manager untouched\n"
              "heads.native cannot reroute a DisplayLink HDMI port. A native connection must\n"
              "already exist. Run `oizys routes` to inspect the current setup.\n", stderr);
        return 0;
    }
    return 1;
}

static int cmd_routes(void) {
    const OizysConfig *config = oizys_config();
    for (int head = 0; head < OIZYS_HEADS; head++) {
        printf("%s: %s\n", HEAD_NAME[head], oizys_config_head_active(head)
               ? "virtual desktop -> capture/encode -> DisplayLink USB -> dock output"
               : "disabled on the dock; no native route is created by this setting");
    }
    printf("heads.native: %s\n\n", config->heads_native < 0 ? "none"
                                                    : HEAD_NAME[config->heads_native]);
    oizys_ddc_list(stdout);
    puts("\nBoth dock HDMI outputs may use DisplayLink. A native output requires a physical\n"
         "GPU path through DP Alt Mode or Thunderbolt, possibly on a separate dock port.\n"
         "DDC/CI monitor control does not change the video route.");
    return check_native_route();
}

/* Indexed by physical head; a slot this run is not driving stays NULL. */
static void destroy_heads(OizysVirtualDisplay **heads) {
    for (int head = 0; head < OIZYS_HEADS; head++) {
        oizys_virtual_display_destroy(heads[head]);
        heads[head] = NULL;
    }
}

static int create_heads(OizysVirtualDisplay **heads, const int *active, int count,
                        const char *const *names, const uint32_t *serials) {
    for (int i = 0; i < count; i++) {
        heads[active[i]] = make_head(names[active[i]], serials[active[i]]);
        if (!heads[active[i]]) {
            destroy_heads(heads);
            return -1;
        }
    }
    return 0;
}

static int any_head_unit_shared(OizysVirtualDisplay **heads, const int *active, int count) {
    for (int i = 0; i < count; i++) {
        if (oizys_display_unit_is_shared(oizys_virtual_display_id(heads[active[i]]))) {
            return 1;
        }
    }
    return 0;
}

static int make_heads(OizysVirtualDisplay **heads) {
    int active[OIZYS_HEADS];
    int count = active_heads(active);
    if (count == 0) {
        fputs("heads.active selects no head; nothing to drive over the dock\n", stderr);
        return -1;
    }
    if (create_heads(heads, active, count, HEAD_NAME, HEAD_SERIAL) != 0) {
        return -1;
    }
    /* macOS needs a moment to publish a freshly created virtual display before its bounds,
       mode and unit number can be read. */
    sleep_seconds(0.5);
    if (!any_head_unit_shared(heads, active, count)) {
        return 0;
    }
    printf("  a head landed on a display unit another display already holds; "
           "recreating on free units\n");
    /*
     * Decoys go first and take the contested low units, so the heads that follow are given
     * free ones and keep them after the decoys are released. The decoys are the pair that
     * carries a throwaway identity: macOS files a saved arrangement under a display's
     * vendor, product and serial, so the heads the user actually arranges have to keep
     * theirs or their positions come back as defaults every session.
     */
    destroy_heads(heads);
    OizysVirtualDisplay *decoys[OIZYS_HEADS] = {NULL, NULL};
    /* Decoys take every contested unit, not just the ones this run needs, so a head that
       would have landed on one is pushed past it. */
    int all[OIZYS_HEADS];
    for (int head = 0; head < OIZYS_HEADS; head++) {
        all[head] = head;
    }
    (void)create_heads(decoys, all, OIZYS_HEADS, SPARE_NAME, SPARE_SERIAL);
    sleep_seconds(0.5);
    int created = create_heads(heads, active, count, HEAD_NAME, HEAD_SERIAL);
    sleep_seconds(0.5);
    destroy_heads(decoys);
    if (created != 0) {
        return -1;
    }
    sleep_seconds(0.5);
    if (any_head_unit_shared(heads, active, count)) {
        fputs("a head is still sharing a display unit; ScreenCaptureKit will scan out the "
              "wrong desktop\n",
              stderr);
        return -1;
    }
    return 0;
}

/* Sidecar is the reason a head ends up mirrored, and it is invisible in the log otherwise:
   the iPad shows up as an ordinary external display. Name it once at startup. */
static void report_sidecar_displays(void) {
    uint32_t ids[16], count = 0;
    if (CGGetOnlineDisplayList(16, ids, &count) != kCGErrorSuccess) {
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (oizys_display_is_sidecar(ids[i])) {
            CGRect bounds = CGDisplayBounds(ids[i]);
            printf("  Sidecar/AirPlay display %u at (%d,%d) %dx%d — kept out of the dock's "
                   "mirror sets\n",
                   ids[i], (int)bounds.origin.x, (int)bounds.origin.y, (int)bounds.size.width,
                   (int)bounds.size.height);
        }
    }
}

static void report_head_modes(const uint32_t *ids, int count) {
    for (int head = 0; head < count; head++) {
        uint32_t width = 0, height = 0;
        double hz = 0;
        if (!ids[head]) {
            continue;
        }
        if (oizys_display_mode(ids[head], &width, &height, &hz) == 0) {
            printf("  head %d: %ux%u @ %.1f Hz\n", head, width, height, hz == 0 ? 60.0 : hz);
        }
    }
}

/* CGDirectDisplayIDs indexed by physical head; a head this run is not driving is 0.
   Returns how many heads are being driven. */
static int head_display_ids(OizysVirtualDisplay **heads, uint32_t *ids) {
    int count = 0;
    for (int head = 0; head < OIZYS_HEADS; head++) {
        ids[head] = heads[head] ? oizys_virtual_display_id(heads[head]) : 0;
        count += ids[head] != 0;
    }
    return count;
}

/* The driven ids, packed left to right, for the layout code. */
static int packed_display_ids(const uint32_t *ids, uint32_t *packed) {
    int count = 0;
    for (int head = 0; head < OIZYS_HEADS; head++) {
        if (ids[head]) {
            packed[count++] = ids[head];
        }
    }
    return count;
}

static int arrange_heads(const uint32_t *ids) {
    uint32_t packed[OIZYS_HEADS];
    int count = packed_display_ids(ids, packed);
    return count ? oizys_displays_arrange(packed, count, OIZYS_HEAD_W, OIZYS_HEAD_H) : -1;
}

/* Put the desk back and seat the heads in one mode set. Two calls are two screen blanks,
   and this runs at login where every blank is visible. */
static int settle_heads(const uint32_t *ids) {
    uint32_t packed[OIZYS_HEADS];
    int count = packed_display_ids(ids, packed);
    return count ? oizys_displays_settle(packed, count, OIZYS_HEAD_W, OIZYS_HEAD_H) : -1;
}

static void cmd_displays(void) {
    puts("creating 1920x1080@60 virtual displays (CGVirtualDisplay) for heads.active");
    puts("they live only while this process runs — Ctrl-C to drop them");
    static OizysVirtualDisplay *heads[OIZYS_HEADS];
    oizys_displays_snapshot();
    if (make_heads(heads) != 0) {
        fputs("CGVirtualDisplay failed\n", stderr);
        destroy_heads(heads);
        (void)oizys_displays_restore();
        exit(1);
    }
    uint32_t ids[OIZYS_HEADS];
    head_display_ids(heads, ids);
    for (int head = 0; head < OIZYS_HEADS; head++) {
        if (ids[head]) {
            printf("  %-12s CGDirectDisplayID %u\n", HEAD_NAME[head], ids[head]);
        }
    }
    if (settle_heads(ids) != 0) {
        fputs("could not seat the Oizys heads; check System Settings > Displays\n", stderr);
        destroy_heads(heads);
        (void)oizys_displays_restore();
        exit(1);
    }
    report_head_modes(ids, OIZYS_HEADS);
    report_sidecar_displays();

    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    void (^release_heads)(void) = ^{
      destroy_heads(heads);
      (void)oizys_displays_restore();
      puts("virtual displays released");
      exit(0);
    };
    dispatch_source_t interrupt =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(interrupt, release_heads);
    dispatch_resume(interrupt);
    dispatch_source_t terminate =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(terminate, release_heads);
    dispatch_resume(terminate);
    dispatch_main();
}

static void cmd_diagnose(int takeover) {
    if (!takeover) {
        puts("refusing to claim USB while DisplayLink Manager may own it");
        puts("re-run: oizys diagnose --takeover");
        return;
    }
    ensure_logs_dir();
    oizys_log_open("logs/native-diagnose.log");
    puts("stopping DisplayLink Manager for a control-only native diagnostic…");
    oizys_stop_displaylink();
    sleep_seconds(0.6);
    OizysSession *session = oizys_session_open(1);
    if (!session) {
        fputs("failed to claim the DisplayLink interface\n", stderr);
        oizys_start_displaylink();
        return;
    }
    OizysDriver *driver = oizys_driver_engage(session, 0x6000);
    if (!driver) {
        fputs("native encrypted-session engagement failed; see logs/native-diagnose.log\n", stderr);
        oizys_session_close(session);
        oizys_start_displaylink();
        return;
    }
    int fetch_result = oizys_driver_fetch_edids(driver);
    for (int head = 0; head < OIZYS_HEADS; head++) {
        OizysHeadStatus status;
        if (oizys_driver_get_head(driver, (uint8_t)head, &status) != 0) {
            continue;
        }
        printf("head %d: selector %u, endpoint 0x%02x, authenticated %s, present %s, "
               "EDID %zu bytes, manufacturer %s\n",
               head, status.ddc_selector, status.video_endpoint,
               status.authenticated ? "true" : "false", status.present ? "true" : "false",
               status.edid_len, status.manufacturer);
    }
    puts(fetch_result == 0 ? "both physical EDIDs validated"
                           : "one or more EDIDs failed validation");
    oizys_driver_destroy(driver);
    oizys_session_close(session);
    oizys_start_displaylink();
    puts("USB claim released; DisplayLink Manager relaunched");
}

/*
 * logs/verify.json. `capture_frames` is NULL for the pattern paths, which have no capture.
 * machine_pass covers everything this process can observe; overall_pass additionally needs
 * a human to say they saw both panels, because a faithfully encoded black frame and a
 * broken encoder are indistinguishable from here.
 */
static int write_verification(OizysSession *session, OizysDriver *driver,
                              const char *expected_output, const int *capture_frames,
                              int capture_head_count, int human_confirmed) {
    uint8_t identity_bytes[64];
    int identity_length =
        oizys_session_get_identity(session, identity_bytes, (int)sizeof(identity_bytes));
    OizysIdentity identity;
    memset(&identity, 0, sizeof(identity));
    int identity_valid =
        identity_length > 0 && oizys_identity_parse(&identity, identity_bytes, identity_length) == 0;
    char firmware[32] = "";
    if (identity_valid) {
        snprintf(firmware, sizeof(firmware), "%u.%u.%u", identity.firmware[0], identity.firmware[1],
                 identity.firmware[2]);
    }

    OizysHub *hubs = calloc(OIZYS_MAX_HUBS, sizeof(*hubs));
    const char *owner = "";
    if (hubs) {
        int hub_count = oizys_usb_probe(hubs, OIZYS_MAX_HUBS);
        for (int i = 0; i < hub_count; i++) {
            if (hubs[i].pid == 0x6000) {
                owner = hubs[i].exclusive_owner;
                break;
            }
        }
    }
    int owner_pass = strcasestr(owner, "oizys") != NULL;

    OizysDriverVerification native;
    memset(&native, 0, sizeof(native));
    int native_valid = oizys_driver_get_verification(driver, &native) == 0;
    int ake_pass =
        native_valid && native.h_prime_verified && native.l_prime_verified && native.v_prime_verified;
    int cp_pass = native_valid && native.cp_ack_frames > 0;

    OizysHeadStatus heads[OIZYS_HEADS];
    int head_valid[OIZYS_HEADS];
    int head_pass[OIZYS_HEADS];
    /* Only heads this run actually drove over the dock. One left on a real display pipe has
       no EDID, no video writes and no capture stream, and none of that is a failure. */
    int heads_pass = 1;
    int driven_heads = 0;
    for (int head = 0; head < OIZYS_HEADS; head++) {
        memset(&heads[head], 0, sizeof(heads[head]));
        if (!oizys_config_head_active(head)) {
            head_valid[head] = 0;
            head_pass[head] = 0;
            continue;
        }
        driven_heads++;
        head_valid[head] = oizys_driver_get_head(driver, (uint8_t)head, &heads[head]) == 0;
        head_pass[head] = head_valid[head] && heads[head].authenticated && heads[head].present &&
                          heads[head].edid_len >= 256 && strcmp(heads[head].manufacturer, "DEL") == 0;
        heads_pass = heads_pass && head_pass[head];
    }
    heads_pass = heads_pass && driven_heads > 0;

    unsigned head0_writes = native_valid ? native.video_writes[0] : 0;
    unsigned head1_writes = native_valid ? native.video_writes[1] : 0;
    int video_pass = 1;
    for (int head = 0; head < OIZYS_HEADS; head++) {
        if (oizys_config_head_active(head)) {
            video_pass = video_pass && (native_valid && native.video_writes[head] > 0);
        }
    }
    int capture_pass = 1;
    if (capture_frames) {
        for (int head = 0; head < capture_head_count && head < OIZYS_HEADS; head++) {
            if (oizys_config_head_active(head)) {
                capture_pass = capture_pass && capture_frames[head] > 0;
            }
        }
    }
    int identity_pass = identity_valid && strcmp(identity.platform, "RidgeDoc") == 0;
    int machine_pass =
        owner_pass && identity_pass && ake_pass && cp_pass && heads_pass && video_pass && capture_pass;

    ensure_logs_dir();
    FILE *file = fopen("logs/verify.json", "w");
    if (!file) {
        fputs("could not write logs/verify.json\n", stderr);
        free(hubs);
        return 0;
    }
    char timestamp[32];
    iso8601_now(timestamp, sizeof(timestamp));

    fputs("{\n", file);
    fprintf(file, "  \"ake\": {\"h_prime\": %s, \"l_prime\": %s, \"v_prime\": %s, \"pass\": %s},\n",
            json_bool(native.h_prime_verified), json_bool(native.l_prime_verified),
            json_bool(native.v_prime_verified), json_bool(ake_pass));
    fprintf(file, "  \"cp\": {\"sealed_ep84_frames\": %u, \"pass\": %s},\n", native.cp_ack_frames,
            json_bool(cp_pass));
    fputs("  \"heads\": [\n", file);
    for (int head = 0; head < OIZYS_HEADS; head++) {
        char endpoint[8] = "";
        if (head_valid[head]) {
            snprintf(endpoint, sizeof(endpoint), "0x%02x", heads[head].video_endpoint);
        }
        fputs("    {", file);
        fprintf(file, "\"logical_head\": %d, \"ddc_selector\": %d, \"video_endpoint\": ", head,
                head_valid[head] ? heads[head].ddc_selector : -1);
        json_puts(file, endpoint);
        fprintf(file, ", \"authenticated\": %s, \"present_bit\": %s, \"edid_bytes\": %zu, ",
                json_bool(head_valid[head] && heads[head].authenticated),
                json_bool(head_valid[head] && heads[head].present),
                head_valid[head] ? heads[head].edid_len : (size_t)0);
        fputs("\"manufacturer\": ", file);
        json_puts(file, head_valid[head] ? heads[head].manufacturer : "");
        fprintf(file, ", \"driven_over_dock\": %s, \"pass\": %s}%s\n",
                json_bool(oizys_config_head_active(head)), json_bool(head_pass[head]),
                head + 1 < OIZYS_HEADS ? "," : "");
    }
    fputs("  ],\n", file);
    fputs("  \"identity\": {\"platform\": ", file);
    json_puts(file, identity_valid ? identity.platform : "");
    fputs(", \"firmware\": ", file);
    json_puts(file, firmware);
    fprintf(file, ", \"pass\": %s},\n", json_bool(identity_pass));
    fprintf(file, "  \"machine_pass\": %s,\n", json_bool(machine_pass));
    fprintf(file, "  \"overall_note\": ");
    json_puts(file, human_confirmed
                        ? "a human confirmed both physical Dells for this run"
                        : "overall_pass remains false until a human confirms both physical Dells");
    fprintf(file, ",\n  \"overall_pass\": %s,\n", json_bool(machine_pass && human_confirmed));
    fputs("  \"physical_output\": {\"expected\": ", file);
    json_puts(file, expected_output);
    fprintf(file, ", \"transport_pass\": %s, \"physical_confirmed\": %s", json_bool(video_pass),
            json_bool(human_confirmed));
    if (capture_frames) {
        fputs(", \"capture_frames\": [", file);
        for (int head = 0; head < capture_head_count; head++) {
            fprintf(file, "%s%d", head ? ", " : "", capture_frames[head]);
        }
        fprintf(file, "], \"capture_pass\": %s", json_bool(capture_pass));
    }
    fputs("},\n", file);
    fputs("  \"timestamp\": ", file);
    json_puts(file, timestamp);
    fputs(",\n", file);
    fputs("  \"usb_owner\": {\"value\": ", file);
    json_puts(file, owner);
    fprintf(file, ", \"pass\": %s},\n", json_bool(owner_pass));
    fprintf(file,
            "  \"video\": {\"endpoint_0x08_writes\": %u, \"endpoint_0x0b_writes\": %u, "
            "\"pass\": %s}\n",
            head0_writes, head1_writes, json_bool(video_pass));
    fputs("}\n", file);
    fclose(file);
    free(hubs);

    puts(machine_pass ? "machine verification PASS → logs/verify.json"
                      : "machine verification FAIL → logs/verify.json");
    return machine_pass;
}

/*
 * Record that a human looked at both panels. Deliberately a separate command run after
 * the fact: a --confirmed flag on `run` would be attesting to something the person has
 * not seen yet. The machine writes what it measured; this adds the only claim the machine
 * cannot make, and refuses to add it to a run the machine already knows failed.
 */
static int cmd_confirm(void) {
    FILE *file = fopen("logs/verify.json", "r");
    if (!file) {
        fputs("no logs/verify.json; run `oizys run --takeover` or `oizys verify` first\n", stderr);
        return 0;
    }
    char text[8192];
    size_t length = fread(text, 1, sizeof(text) - 1, file);
    fclose(file);
    text[length] = '\0';

    if (!strstr(text, "\"machine_pass\": true")) {
        fputs("machine_pass is false in logs/verify.json; the run failed its own checks and\n"
              "cannot be confirmed. Look at logs/run.log for why.\n",
              stderr);
        return 0;
    }
    char *pass = strstr(text, "\"overall_pass\": false");
    if (!pass) {
        puts("logs/verify.json is already confirmed");
        return 1;
    }
    /* The file is written by write_verification just above, so both spans are fixed-width
       and known; "false" -> "true " keeps every offset stable. */
    char *physical = strstr(text, "\"physical_confirmed\": false");
    if (!physical) {
        fputs("verification report has no pending physical confirmation\n", stderr);
        return 0;
    }
    memcpy(pass + strlen("\"overall_pass\": "), "true ", 5);
    memcpy(physical + strlen("\"physical_confirmed\": "), "true ", 5);
    /* Space-padded to the pending note's exact length rather than counted by hand, so
       every later offset in the buffer stays put. */
    static const char kPending[] =
        "overall_pass remains false until a human confirms both physical Dells";
    static const char kConfirmed[] = "a human confirmed both physical Dells for this run";
    char *note = strstr(text, kPending);
    if (note && sizeof(kConfirmed) <= sizeof(kPending)) {
        size_t written = sizeof(kConfirmed) - 1;
        memcpy(note, kConfirmed, written);
        memset(note + written, ' ', (sizeof(kPending) - 1) - written);
    }
    file = fopen("logs/verify.json", "w");
    if (!file) {
        fputs("could not rewrite logs/verify.json\n", stderr);
        return 0;
    }
    fwrite(text, 1, strlen(text), file);
    fclose(file);
    puts("confirmed → logs/verify.json overall_pass is true");
    return 1;
}

static int cmd_patterns(int takeover, int seconds, int confirmed) {
    if (!takeover) {
        puts("refusing to claim USB while DisplayLink Manager may own it");
        puts("re-run: oizys patterns --takeover --seconds 90");
        return 0;
    }
    if (!check_native_route()) return 0;
    ensure_logs_dir();
    oizys_log_open("logs/native-patterns.log");
    puts("stopping DisplayLink Manager and claiming the Ridge dock…");
    oizys_stop_displaylink();
    sleep_seconds(0.6);
    OizysSession *session = oizys_session_open(1);
    if (!session) {
        fputs("failed to claim the DisplayLink interface\n", stderr);
        oizys_start_displaylink();
        return 0;
    }
    int ok = 0;
    OizysDriver *driver = oizys_driver_engage(session, 0x6000);
    if (!driver) {
        fputs("native encrypted-session engagement failed; see logs/native-patterns.log\n", stderr);
        goto release;
    }
    for (int head = 0; head < OIZYS_HEADS; head++) {
        if (!oizys_config_head_active(head)) {
            printf("head %d is disabled on the dock; no video sent\n", head);
            continue;
        }
        if (oizys_driver_fetch_edid(driver, (uint8_t)head) != 0) {
            fprintf(stderr, "head %d did not return a valid physical EDID\n", head);
            goto destroy;
        }
        printf("training physical head %d at 1920x1080@60…\n", head);
        if (oizys_driver_activate_1080p60(driver, (uint8_t)head) != 0) {
            fprintf(stderr, "head %d mode activation failed; see logs/native-patterns.log\n", head);
            goto destroy;
        }
    }
    printf("native video active for %ds: head 0 red/blue, head 1 green/yellow\n", seconds);
    time_t deadline = time(NULL) + (seconds > 0 ? seconds : 1);
    int phase = 0;
    while (time(NULL) < deadline) {
        uint8_t colour[OIZYS_HEADS][3] = {{(uint8_t)(phase ? 0 : 255), 0, (uint8_t)(phase ? 255 : 0)},
                                          {(uint8_t)(phase ? 255 : 0), 255, 0}};
        for (int head = 0; head < OIZYS_HEADS; head++) {
            if (!oizys_config_head_active(head)) {
                continue;
            }
            if (oizys_driver_present_solid(driver, (uint8_t)head, colour[head][0], colour[head][1],
                                           colour[head][2]) < 0) {
                fputs("video presentation failed; see logs/native-patterns.log\n", stderr);
                goto destroy;
            }
        }
        phase = !phase;
        sleep_seconds(1);
    }
    ok = write_verification(session, driver,
                            "head 0 red/blue; head 1 green/yellow, alternating each second", NULL,
                            0, confirmed);
destroy:
    oizys_driver_destroy(driver);
release:
    oizys_session_close(session);
    oizys_start_displaylink();
    puts("USB claim released; DisplayLink Manager relaunched");
    return ok;
}

/* Startup owns these until dispatch_main; signal/watchdog teardown then stays on main. */
static struct {
    OizysCapture *capture;
    OizysVirtualDisplay *heads[OIZYS_HEADS];
    OizysDriver *driver;
    OizysSession *session;
    int shutting_down;
    int supervisor_fd;
} g_run;

/* How long the capture worker may go without running the control clock before the
   watchdog stops vouching for it. Far above any real frame (a keyframe is tens of ms, and a
   USB write that times out at 2 s fails the head on its own), far below the supervisor's
   15 s heartbeat timeout, so a hang is restarted within about that timeout. */
#define WORKER_STALL_MS 5000
static int reported_stall;

static void run_shutdown(const char *reason, int code) {
    if (g_run.shutting_down) {
        return;
    }
    g_run.shutting_down = 1;
    puts(reason);
    if (g_run.capture) {
        oizys_capture_stop(g_run.capture);
        g_run.capture = NULL;
    }
    destroy_heads(g_run.heads);
    oizys_displays_restore();
    if (g_run.driver) {
        oizys_driver_destroy(g_run.driver);
        g_run.driver = NULL;
    }
    if (g_run.session) {
        oizys_session_close(g_run.session);
        g_run.session = NULL;
    }
    if (g_run.supervisor_fd < 0) {
        oizys_start_displaylink();
        puts("released hub, DisplayLink Manager relaunched");
    } else {
        close(g_run.supervisor_fd);
        puts("released hub; Oizys supervisor owns recovery");
    }
    exit(code);
}

static int cmd_run(int takeover, int profile, int stats, int supervisor_fd) {
    if (!takeover) {
        puts("refusing to claim USB while DisplayLink Manager may own it");
        puts("re-run: oizys run --takeover");
        return 0;
    }
    if (!check_native_route()) return 0;
    g_run.supervisor_fd = supervisor_fd;
    if (supervisor_fd >= 0) signal(SIGPIPE, SIG_IGN);
    ensure_logs_dir();
    oizys_log_open("logs/run.log");
    puts("logging to logs/run.log");
    if (supervisor_fd < 0) {
        puts("stopping DisplayLink Manager…");
        oizys_stop_displaylink();
        sleep_seconds(0.6);
    }

    g_run.session = oizys_session_open(1);
    if (!g_run.session) {
        fputs("failed to claim IOUSBHostInterface ff/00/03\n", stderr);
        if (supervisor_fd < 0) oizys_start_displaylink();
        return 0;
    }
    g_run.driver = oizys_driver_engage(g_run.session, 0x6000);
    if (!g_run.driver) {
        fputs("native encrypted-session engagement failed; see logs/run.log\n", stderr);
        oizys_session_close(g_run.session);
        if (supervisor_fd < 0) oizys_start_displaylink();
        return 0;
    }
    /*
     * Only the heads this run drives over the dock. An omitted head is disabled here.
     * Never getting its mode activated is exactly what keeps the encoder, the
     * capture stream and the video endpoint off it -- oizys_driver_present_bgra_mosaic and
     * oizys_driver_refresh_head both refuse a head that was never armed.
     */
    for (int head = 0; head < OIZYS_HEADS; head++) {
        if (!oizys_config_head_active(head)) {
            printf("head %d (%s) is disabled on the dock; no video sent\n",
                   head, HEAD_NAME[head]);
            continue;
        }
        if (oizys_driver_fetch_edid(g_run.driver, (uint8_t)head) != 0 ||
            oizys_driver_activate_1080p60(g_run.driver, (uint8_t)head) != 0) {
            fprintf(stderr, "physical head %d failed EDID or mode activation; see logs/run.log\n",
                    head);
            run_shutdown("aborting", 1);
        }
    }
    /* Authentication and mode setting are done; from here every control reply is drained
       and discarded by the control clock, so a backlog must not end the session. */
    oizys_session_set_lossy(g_run.session, 1);
    /* Creating virtual displays re-lays-out the whole desktop, the iPad included. Take the
       arrangement first so it can be put back. */
    oizys_displays_snapshot();
    if (make_heads(g_run.heads) != 0) {
        fputs("could not create the Oizys CGVirtualDisplays on unshared display units\n", stderr);
        run_shutdown("aborting", 1);
    }
    uint32_t ids[OIZYS_HEADS];
    int driven = head_display_ids(g_run.heads, ids);
    if (settle_heads(ids) != 0) {
        fputs("could not seat the Oizys heads; check System Settings > Displays\n", stderr);
        run_shutdown("aborting", 1);
    }
    printf("physical endpoints trained; %d virtual display%s (%u, %u)\n", driven,
           driven == 1 ? "" : "s", ids[0], ids[1]);
    report_head_modes(ids, OIZYS_HEADS);
    /* Sidecar reports through several reconfiguration callbacks as it attaches and the
       mirror set is not in place until the last of them, so one arrange at startup can land
       before the state it is meant to fix even exists. Retry, then keep watching. */
    for (int attempt = 0; attempt < 5; attempt++) {
        int mirrored = 0;
        for (int head = 0; head < OIZYS_HEADS; head++) {
            mirrored = mirrored || (ids[head] && oizys_display_is_mirrored(ids[head]));
        }
        if (!mirrored) {
            break;
        }
        sleep_seconds(0.4);
        arrange_heads(ids);
    }
    for (int head = 0; head < OIZYS_HEADS; head++) {
        /* Encoding a mirror would drive the dock with some other display's desktop, at that
           display's aspect ratio. */
        if (ids[head] && oizys_display_is_mirrored(ids[head])) {
            fprintf(stderr, "head %d is still in a mirror set; turn mirroring off for it\n", head);
            run_shutdown("aborting", 1);
        }
    }
    uint32_t packed[OIZYS_HEADS];
    oizys_displays_watch(packed, packed_display_ids(ids, packed), OIZYS_HEAD_W, OIZYS_HEAD_H);
    report_sidecar_displays();

    puts("starting ScreenCaptureKit desktop forwarding…");
    if (profile) {
        oizys_profile_reset();
        oizys_profile_enable(1);
    }
    char capture_error[256] = "";
    g_run.capture =
        oizys_capture_start(ids, OIZYS_HEADS, g_run.driver, capture_error, sizeof(capture_error));
    if (!g_run.capture) {
        fprintf(stderr, "ScreenCaptureKit start failed: %s\n", capture_error);
        fputs("grant Screen Recording access to oizys, then retry\n", stderr);
        run_shutdown("aborting", 1);
    }
    for (int waited = 0; waited < 50; waited++) {
        int ready = 1;
        for (int head = 0; head < OIZYS_HEADS; head++) {
            ready = ready && (!ids[head] || oizys_capture_frames(g_run.capture, head) > 0);
        }
        if (ready) {
            break;
        }
        sleep_seconds(0.1);
    }
    int frames[OIZYS_HEADS];
    for (int head = 0; head < OIZYS_HEADS; head++) {
        frames[head] = ids[head] ? oizys_capture_frames(g_run.capture, head) : 0;
        if (ids[head] && frames[head] == 0) {
            fprintf(stderr, "ScreenCaptureKit delivered no initial frame for head %d\n", head);
            run_shutdown("aborting", 1);
        }
    }
    oizys_capture_start_refresh_clock(g_run.capture, g_run.driver, OIZYS_HEADS,
                                      oizys_config()->refresh_clock_hz);
    char summary[160] = "";
    for (int head = 0; head < OIZYS_HEADS; head++) {
        if (ids[head]) {
            snprintf(summary + strlen(summary), sizeof(summary) - strlen(summary),
                     "%shead %d %s Haar desktop", summary[0] ? "; " : "", head, HEAD_NAME[head]);
        }
    }
    if (OIZYS_DIAGNOSTICS) write_verification(g_run.session, g_run.driver, summary, frames, OIZYS_HEADS, 0);
    puts("");
    if (driven == OIZYS_HEADS) {
        puts("live extended desktop active. Look at both Dells now:");
        puts("  - each panel shows its own half of the desktop, not a copy of the other");
    } else {
        puts("live extended desktop active. Look at the dock-driven Dell now:");
        puts("  - it shows its own part of the desktop, not a copy of another display");
    }
    puts("  - dragging a window across updates without smearing or stale blocks");
    puts("  - the picture survives a still desktop for a minute (that is the keepalive)");
    puts("");
    puts(supervisor_fd < 0 ? "Ctrl-C restores DisplayLink Manager. If the panels were right, run:"
                          : "Oizys owns recovery. Ctrl-C stops the service. To confirm the panels, run:");
    puts("  build/Release/oizys confirm");
    const char head_mask = (char)('0' + (ids[0] ? 1 : 0) + (ids[1] ? 2 : 0));

    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    dispatch_queue_t main_queue = dispatch_get_main_queue();
    dispatch_source_t interrupt =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, main_queue);
    dispatch_source_set_event_handler(interrupt, ^{
      run_shutdown("interrupt received", 0);
    });
    dispatch_resume(interrupt);
    dispatch_source_t terminate =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, main_queue);
    dispatch_source_set_event_handler(terminate, ^{
      run_shutdown("termination requested", 0);
    });
    dispatch_resume(terminate);

    dispatch_source_t watchdog =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, main_queue);
    dispatch_source_set_timer(watchdog, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                              NSEC_PER_SEC, 100 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(watchdog, ^{
      for (int head = 0; head < OIZYS_HEADS; head++) {
          if (oizys_capture_failure(g_run.capture, head)) {
              char reason[96];
              snprintf(reason, sizeof(reason),
                       "head %d forwarding failed; releasing the session", head);
              run_shutdown(reason, 1);
          }
      }
      /* The heartbeat has to vouch for the capture worker, not for this queue. If the worker
         hangs (a framework or USB call that never returns), the control clock stops, the
         dock drops the link, and nothing on that queue can report it. Withholding the
         heartbeat lets the supervisor's timeout restart the session instead. */
      int age = oizys_driver_service_age_ms(g_run.driver);
      if (age < 0 || age > WORKER_STALL_MS) {
          if (!reported_stall) {
              fprintf(stderr, "capture worker has not serviced the dock for %d ms; "
                              "withholding the supervisor heartbeat\n", age);
              reported_stall = 1;
          }
          return;
      }
      if (reported_stall) {
          fputs("capture worker resumed; supervisor heartbeat restored\n", stderr);
          reported_stall = 0;
      }
      if (g_run.supervisor_fd >= 0 && write(g_run.supervisor_fd, &head_mask, 1) < 0 &&
          errno != EAGAIN && errno != EINTR) {
          run_shutdown("Oizys supervisor disappeared", 1);
      }
    });
    dispatch_resume(watchdog);

    /* Live-path profile. The encoder zones alone say nothing about why a desktop feels
       sluggish: the capture callbacks, the control clocks and the USB writes all share one
       serial queue, and it is the sum of their wall time against the wall clock that says
       whether that queue is saturated. */
    dispatch_source_t reporter = NULL;
    if (profile || stats) {
        reporter = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, main_queue);
        dispatch_source_set_timer(reporter, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                                  5 * NSEC_PER_SEC, 100 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(reporter, ^{
          static int window;
          char title[96];
          int frames0 = oizys_capture_frames(g_run.capture, 0);
          int frames1 = oizys_capture_frames(g_run.capture, 1);
          snprintf(title, sizeof(title), "5 s window %d — capture frames %d / %d", ++window,
                   frames0, frames1);
          oizys_capture_profile_report(g_run.capture, title);
        });
        dispatch_resume(reporter);
    }
    dispatch_main();
    return 1;
}

static int cmd_config(int argc, char **argv) {
    const char *action = argc > 0 ? argv[0] : "list";
    if (strcmp(action, "list") == 0) {
        if (has_flag(argc, argv, "--json")) oizys_config_print_json(stdout);
        else oizys_config_print(stdout);
        return 1;
    }
    if (strcmp(action, "selftest") == 0) {
        int failures = oizys_config_selftest() + oizys_ports_selftest()
                       + oizys_calibration_selftest();
        if (failures) {
            fprintf(stderr, "config self-test: %d check(s) failed\n", failures);
            return 0;
        }
        puts("config self-test passed");
        return 1;
    }
    if (strcmp(action, "reset") == 0) {
        if (oizys_config_reset() != 0) {
            return 0;
        }
        printf("removed %s\n", oizys_config_path());
        return 1;
    }
    if (strcmp(action, "get") == 0 && argc > 1) {
        char value[64];
        if (oizys_config_get(argv[1], value, sizeof(value)) != 0) {
            fprintf(stderr, "unknown key %s\n", argv[1]);
            return 0;
        }
        puts(value);
        return 1;
    }
    if (strcmp(action, "set") == 0 && argc > 2) {
        int rc = oizys_config_set(argv[1], argv[2]);
        if (rc == -1) {
            fprintf(stderr, "unknown key %s\n", argv[1]);
            return 0;
        }
        if (rc == -2) {
            fprintf(stderr, "%s will not take the value %s\n", argv[1], argv[2]);
            return 0;
        }
        if (rc != 0) {
            fputs("Could not persist the setting.\n", stderr);
            return 0;
        }
        char stored[64];
        oizys_config_get(argv[1], stored, sizeof(stored));
        printf("%s = %s\n", argv[1], stored);
        return 1;
    }
    fputs("oizys config list | get <key> | set <key> <value> | reset | selftest\n", stderr);
    return 0;
}

static int worker_status_fd(int argc, char **argv) {
    for (int i = 0; i < argc; i++) {
        if (strncmp(argv[i], "--worker-fd=", 12)) continue;
        char *end;
        errno = 0;
        long value = strtol(argv[i] + 12, &end, 10);
        struct stat info;
        if (errno || *end || value < 3 || value > INT_MAX ||
            fstat((int)value, &info) || !S_ISFIFO(info.st_mode)) return -2;
        fcntl((int)value, F_SETFD, FD_CLOEXEC);
        return (int)value;
    }
    return -1;
}

static int cmd_serve(int takeover, int profile, int stats, pid_t owner) {
    if (!takeover) {
        fputs("service takeover requires `oizys serve --takeover`\n", stderr);
        return 0;
    }
    if (!check_native_route()) return 0;
    int active[OIZYS_HEADS];
    if (!active_heads(active)) {
        fputs("heads.active selects no head; leaving DisplayLink untouched\n", stderr);
        return 0;
    }
    if (!CGPreflightScreenCaptureAccess()) {
        fputs("Screen Recording permission is required before takeover; leaving DisplayLink untouched\n",
              stderr);
        /*
         * Ask only when a person typed this. Under launchd there is nobody to answer and the
         * job is respawned every few seconds, so requesting here put the system's permission
         * dialog on screen over and over with no way to make it stop -- the one thing worse
         * than not asking. The service says why on stderr, which the login agent now keeps;
         * the app and the installer own the asking, and both have somebody in front of them.
         */
        if (isatty(STDERR_FILENO)) {
            CGRequestScreenCaptureAccess();
        }
        return 0;
    }
    char path[PATH_MAX], resolved[PATH_MAX];
    uint32_t capacity = sizeof(path);
    if (_NSGetExecutablePath(path, &capacity) || !realpath(path, resolved)) return 0;
    return oizys_supervise(resolved, profile, stats, owner);
}

/* `0x10` or `16`; -1 when it is neither. */
static int parse_vcp_code(const char *text) {
    char *end = NULL;
    long value = strtol(text, &end, 0);
    if (end == text || *end || value < 0 || value > 0xff) {
        return -1;
    }
    return (int)value;
}

static int cmd_ddc(int argc, char **argv) {
    uint32_t requested = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--display")) continue;
        char *end = NULL;
        errno = 0;
        unsigned long value = i + 1 < argc ? strtoul(argv[i + 1], &end, 0) : 0;
        if (errno || !value || value > UINT32_MAX || !end || *end ||
            !CGDisplayIsOnline((uint32_t)value)) {
            fputs("--display requires an online display ID from `oizys monitors`.\n", stderr); return 0;
        }
        requested = (uint32_t)value;
        memmove(argv + i, argv + i + 2, (size_t)(argc - i - 2) * sizeof(*argv));
        argc -= 2; i--;
    }
    const char *action = argc > 0 ? argv[0] : "list";
    if (strcmp(action, "list") == 0) {
        oizys_ddc_list(stdout);
        return 1;
    }
    uint32_t id = requested ? requested : oizys_ddc_native_display_id();
    if (!id) {
        fputs("no display has an I2C path; run `oizys ddc list`\n", stderr);
        return 0;
    }
    OizysDDCDisplay *display = oizys_ddc_open(id);
    if (!display) {
        fprintf(stderr, "display %u has no DDC/CI channel\n", id);
        return 0;
    }
    int ok = 0;
    if (strcmp(action, "caps") == 0) {
        char caps[2048];
        if (oizys_ddc_capabilities(display, caps, sizeof(caps)) == 0 && caps[0]) {
            printf("display %u capabilities:\n%s\n", id, caps);
            ok = 1;
        } else {
            fputs("the display did not answer a capabilities request\n", stderr);
        }
    } else if (strcmp(action, "dump") == 0) {
        printf("display %u, standard MCCS features it answers:\n", id);
        oizys_ddc_dump(display, stdout);
        ok = 1;
    } else if (strcmp(action, "get") == 0 && argc > 1) {
        int code = parse_vcp_code(argv[1]);
        uint16_t current = 0, maximum = 0;
        if (code < 0) {
            fprintf(stderr, "%s is not a VCP code\n", argv[1]);
        } else if (oizys_ddc_get_vcp(display, (uint8_t)code, &current, &maximum) == 0) {
            const char *name = oizys_ddc_vcp_name((uint8_t)code);
            printf("0x%02x %s = %u (max %u)\n", code, name ? name : "(manufacturer-specific)",
                   current, maximum);
            ok = 1;
        } else {
            fprintf(stderr, "display %u did not answer VCP 0x%02x\n", id, code);
        }
    } else if (strcmp(action, "set") == 0 && argc > 2) {
        int code = parse_vcp_code(argv[1]);
        char *end = NULL;
        errno = 0;
        long value = strtol(argv[2], &end, 0);
        if (code < 0 || errno || end == argv[2] || *end || value < 0 || value > 0xffff) {
            fputs("usage: oizys ddc set <code> <value>\n", stderr);
        } else if (oizys_ddc_set_vcp(display, (uint8_t)code, (uint16_t)value) == 0) {
            uint16_t current = 0, maximum = 0;
            if (oizys_ddc_get_vcp(display, (uint8_t)code, &current, &maximum) == 0) {
                printf("0x%02x = %u (max %u)\n", code, current, maximum);
            } else {
                printf("0x%02x written; the display does not read it back\n", code);
            }
            ok = 1;
        } else {
            fprintf(stderr, "display %u refused VCP 0x%02x\n", id, code);
        }
    } else {
        fputs("oizys ddc list | caps | dump | get <code> | set <code> <value>\n", stderr);
    }
    oizys_ddc_close(display);
    return ok;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    int terminal_result = oizys_terminal_command(argc, argv);
    if (terminal_result >= 0) return terminal_result;
    const char *command = argc > 1 ? argv[1] : "help";
    int rest_argc = argc > 2 ? argc - 2 : 0;
    char **rest = argc > 2 ? argv + 2 : argv + argc;
    int takeover = has_flag(rest_argc, rest, "--takeover");
    int confirmed = has_flag(rest_argc, rest, "--confirmed");

    if (strcmp(command, "build-info") == 0) {
        printf("{\"product\":\"Oizys\",\"diagnostics\":%s,\"verbose\":%s,\"displaylink_fallback\":%s}\n",
               OIZYS_DIAGNOSTICS ? "true" : "false", OIZYS_VERBOSE ? "true" : "false",
               OIZYS_ALLOW_DISPLAYLINK ? "true" : "false");
        return 0;
    }
    if (!OIZYS_DIAGNOSTICS && (has_flag(rest_argc, rest, "--stats") ||
        has_flag(rest_argc, rest, "--profile") || strcmp(command, "profile") == 0 ||
        strcmp(command, "bench") == 0 || strcmp(command, "verify") == 0 || strcmp(command, "patterns") == 0 ||
        strcmp(command, "diagnose") == 0 || strcmp(command, "confirm") == 0 ||
        strcmp(command, "displays") == 0 ||
        (strcmp(command, "config") == 0 && rest_argc > 0 && strcmp(rest[0], "selftest") == 0))) {
        fputs("This Oizys build excludes developer diagnostics. Use a debug build.\n", stderr);
        return 2;
    }
    if (!OIZYS_ALLOW_DISPLAYLINK && strcmp(command, "start-dlm") == 0) {
        fputs("DisplayLink fallback is excluded from this Oizys build.\n", stderr); return 2;
    }
    if (strcmp(command, "config") == 0) {
        return cmd_config(rest_argc, rest) ? 0 : 1;
    }
    if (strcmp(command, "ddc") == 0) {
        return cmd_ddc(rest_argc, rest) ? 0 : 1;
    }
    if (strcmp(command, "calibrate") == 0) {
        return cmd_calibrate(rest_argc, rest);
    }
    if (strcmp(command, "ports") == 0) {
        return cmd_ports(has_flag(rest_argc, rest, "--json"));
    }
    if (strcmp(command, "probe") == 0) {
        cmd_probe();
    } else if (strcmp(command, "routes") == 0) {
        return cmd_routes() ? 0 : 1;
    } else if (strcmp(command, "displays") == 0) {
        cmd_displays();
    } else if (strcmp(command, "diagnose") == 0) {
        cmd_diagnose(takeover);
    } else if (strcmp(command, "patterns") == 0) {
        return cmd_patterns(takeover, seconds_argument(rest_argc, rest, 90), confirmed) ? 0 : 1;
    } else if (strcmp(command, "verify") == 0) {
        return cmd_patterns(takeover, seconds_argument(rest_argc, rest, 3), confirmed) ? 0 : 1;
    } else if (strcmp(command, "run") == 0) {
        int worker_fd = worker_status_fd(rest_argc, rest);
        if (worker_fd == -2) {
            fputs("invalid worker status descriptor\n", stderr);
            return 1;
        }
        int lease = worker_fd < 0 ? oizys_lock_driver() : -1;
        if (worker_fd < 0 && lease < 0) {
            fputs("Another Oizys driver is running. Stop it with `oizys service stop`.\n", stderr);
            return 1;
        }
        int result = cmd_run(takeover, has_flag(rest_argc, rest, "--profile"),
                             has_flag(rest_argc, rest, "--stats"), worker_fd) ? 0 : 1;
        if (lease >= 0) close(lease);
        return result;
    } else if (strcmp(command, "serve") == 0) {
        pid_t owner = 0;
        for (int i = 0; i < rest_argc; i++) {
            if (strncmp(rest[i], "--owner-pid=", 12)) continue;
            owner = (pid_t)strtol(rest[i] + 12, NULL, 10);
            if (owner <= 1) { fputs("invalid owner process\n", stderr); return 1; }
        }
        return cmd_serve(takeover, has_flag(rest_argc, rest, "--profile"),
                         has_flag(rest_argc, rest, "--stats"), owner) ? 0 : 1;
    } else if (strcmp(command, "confirm") == 0) {
        return cmd_confirm() ? 0 : 1;
    } else if (strcmp(command, "bench") == 0) {
        return oizys_bench_encoder();
    } else if (strcmp(command, "profile") == 0) {
        return oizys_profile_encoder();
    } else if (strcmp(command, "stop-dlm") == 0) {
        oizys_stop_displaylink();
        puts("DisplayLink Manager jobs stopped");
    } else if (strcmp(command, "start-dlm") == 0) {
        oizys_start_displaylink();
        puts("asked LaunchServices to open DisplayLink Manager");
    } else {
        print_usage();
    }
    return 0;
}
