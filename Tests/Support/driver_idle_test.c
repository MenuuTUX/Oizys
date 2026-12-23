/* Regression for content-aware idle detection and the light/full rate choice. The unchanged-frame path must not
 * refresh last_change_ns, otherwise capture never reaches its low-rate target. */
#define OIZYS_LOG_IMPLEMENTATION
#define oizys_session_bulk_out_frame mock_write
#define oizys_config_head_standby_s mock_standby
#define oizys_config_head_keepalive_s mock_keepalive
#include "../../Sources/OizysCore/driver.c"
#include <pthread.h>

static OizysConfig config;
const OizysConfig *oizys_config(void) { return &config; }
static int standby_s, keepalive_s;
int mock_standby(int head) { return standby_s; }
int mock_keepalive(int head) { return keepalive_s; }
static int writes;
int mock_write(OizysSession *session, uint8_t ep, const void *data, size_t length) {
    if (!data || !length) return -1;
    writes++;
    return (int)length;
}

static void *exercise(void *raw) {
    OizysDriver *driver = raw;
    uint8_t *surface = calloc(1920 * 1080 * 4, 1);
    if (!surface) return (void *)4;
    if (present_bgra_mosaic(driver, 0, surface, 1920 * 4, 1920, 1080, NULL, 0) != 0) return (void *)4;
    if (driver->last_change_ns[0] != 1) return (void *)5;
    if (oizys_driver_capture_fps_target(driver) != 10) return (void *)6;
    /* A head that is changing a little runs at the light rate; a big change, at full rate. */
    driver->last_change_ns[0] = monotonic_ns();
    driver->damage_pm[0] = 20;
    if (oizys_driver_capture_fps_target(driver) != 30) return (void *)7;
    driver->damage_pm[0] = 400;
    if (oizys_driver_capture_fps_target(driver) != 60) return (void *)8;
    /* Large motion that has only just started stays at full rate; once it has lasted long
       enough to be video it drops to the video rate. */
    driver->heavy_since_ns[0] = monotonic_ns();
    if (oizys_driver_capture_fps_target(driver) != 60) return (void *)9;
    driver->heavy_since_ns[0] = monotonic_ns() - 9000000000ull;
    if (oizys_driver_capture_fps_target(driver) != 30) return (void *)10;
    /* A right-only stream and a two-screen mix must both index the physical head. */
    config.power_idle_after_s = 20;
    config.power_video_fps = 24;
    driver->active[1] = 1;
    driver->last_change_ns[1] = 1;
    if (oizys_driver_head_capture_fps(driver, 0) != 24 ||
        oizys_driver_head_capture_fps(driver, 1) != 10) return (void *)11;
    driver->last_change_ns[1] = monotonic_ns();
    driver->damage_pm[1] = 300;
    if (oizys_driver_head_capture_fps(driver, 1) != 60 ||
        oizys_driver_head_capture_fps(driver, 0) != 24) return (void *)12;
    driver->last_change_ns[1] -= 2000000000ull;
    if (oizys_driver_head_capture_fps(driver, 1) != 30) return (void *)13;
    driver->active[0] = 0;
    config.capture_fps = 18;
    if (oizys_driver_capture_fps_target(driver) != 18) return (void *)14;
    config.power_saving = 0;
    driver->last_change_ns[1] = 1;
    if (oizys_driver_head_capture_fps(driver, 1) != 18) return (void *)15;
    config.power_saving = 1;
    config.capture_fps = 60;

    /* Exercise the full presentation path with a synchronous fake USB endpoint. */
    oizys_damage_init(&driver->damage[1], 1920, 1080);
    driver->last_change_ns[1] = 0;
    driver->damage_pm[1] = 0;
    if (present_bgra_mosaic(driver, 1, surface, 1920 * 4, 1920, 1080, NULL, 0) ||
        writes != OIZYS_DAMAGE_REPEATS || driver->damage_pm[1]) return (void *)16;
    driver->last_change_ns[1] = 1;
    surface[0] = 255;
    if (present_bgra_mosaic(driver, 1, surface, 1920 * 4, 1920, 1080, NULL, 0) ||
        driver->damage[1].changed != 1 || driver->last_change_ns[1] == 1) return (void *)17;
    uint64_t change = driver->last_change_ns[1];
    for (int i = 0; i < OIZYS_DAMAGE_REPEATS; ++i) {
        if (present_bgra_mosaic(driver, 1, surface, 1920 * 4, 1920, 1080, NULL, 0) ||
            driver->damage[1].changed || driver->last_change_ns[1] != change) return (void *)18;
    }
    if (writes != 2 * OIZYS_DAMAGE_REPEATS || driver->damage[1].repeats_left) return (void *)19;
    driver->active[0] = 1;
    driver->recode[0] = 1;
    uint8_t *buffer = driver->stream_bytes;
    if (present_bgra_mosaic(driver, 0, surface, 1920 * 4, 1920, 1080, NULL, 0) ||
        buffer != driver->stream_bytes || writes != 3 * OIZYS_DAMAGE_REPEATS) return (void *)20;
    /* Identical captures must not wake a blank panel. The first real change
       needs a full repaint, even if it only affects a single strip. */
    standby_s = 1;
    driver->last_change_ns[1] = 1;
    driver->blanked[1] = 1;
    driver->recode[1] = 1;
    if (oizys_driver_head_needs_recode(driver, 1) ||
        present_bgra_mosaic(driver, 1, surface, 1920 * 4, 1920, 1080, NULL, 0) ||
        !driver->blanked[1] || writes != 3 * OIZYS_DAMAGE_REPEATS) return (void *)21;
    surface[4] = 255;
    if (present_bgra_mosaic(driver, 1, surface, 1920 * 4, 1920, 1080, NULL, 0) ||
        driver->blanked[1] || driver->recode[1] || driver->last_change_ns[1] == 1 ||
        writes != 4 * OIZYS_DAMAGE_REPEATS) return (void *)22;
    /* A keepalive is a replay, even if triggered by an unchanged capture. */
    standby_s = 0;
    keepalive_s = 1;
    change = driver->last_change_ns[1];
    driver->last_video_ns[1] = 1;
    if (present_bgra_mosaic(driver, 1, surface, 1920 * 4, 1920, 1080, NULL, 0) ||
        driver->last_change_ns[1] != change || writes != 5 * OIZYS_DAMAGE_REPEATS) return (void *)23;
    free(surface);
    return 0;
}

int main(void) {
    OizysDriver *driver = calloc(1, sizeof(*driver));
    if (!driver) return 2;
    const OizysDL3Profile *profile = oizys_dl3_profile(0x6000);
    if (!profile) return 2;
    driver->profile = profile;
    driver->active[0] = 1;
    driver->gain_q8[0] = 256;
    driver->contrast_q8[0] = 256;
    oizys_damage_init(&driver->damage[0], 1920, 1080);
    int presentations = 0;
    uint8_t *surface = calloc(1920 * 1080 * 4, 1);
    OizysStrip *owed = malloc(sizeof(*owed) * OIZYS_MAX_STRIPS);
    if (!surface || !owed) return 2;
    if (oizys_damage_plan(&driver->damage[0], surface, 1920 * 4, owed,
                           OIZYS_MAX_STRIPS, &presentations) <= 0) return 3;
    oizys_damage_presented(&driver->damage[0]);
    driver->last_change_ns[0] = 1;
    config.power_saving = 1;
    config.capture_fps = 60;
    config.power_idle_fps = 10;
    config.power_light_fps = 30;
    config.power_video_fps = 30;
    config.power_idle_after_s = 1;
    config.encode_parallel_threshold = 64;
    pthread_t thread;
    if (pthread_create(&thread, NULL, exercise, driver) != 0) return 4;
    void *result = NULL;
    pthread_join(thread, &result);
    if (result) return (int)(uintptr_t)result;
    free(owed);
    free(surface);
    oizys_driver_destroy(driver);
    return 0;
}
