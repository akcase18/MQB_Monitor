/**
 * @file main.cpp
 * @brief Composition root. Builds the target board's Platform, the core::
 * domain stack, and the gui:: presentation stack on top of it. This is the only
 * file that references a concrete platform_get() implementation, and the only
 * place that depends on both core:: and gui:: directly outside of gui/bindings.
 */

#include "mem_placement.hpp"
#include "platform.hpp"
#include "theme.hpp"

#include "auto_brightness.hpp"
#include "config_store.hpp"
#include "logger.hpp"
#include "scheduler.hpp"
#include "signal_catalog.hpp"
#include "signal_poller.hpp"
#include "signal_store.hpp"
#include "slcan.hpp"
#include "uds_client.hpp"

#include "remote_ap_controller.hpp"
#include "remote_config_link.hpp"
#include "remote_config_server.hpp"
#include "remote_ota_controller.hpp"

#include "configurator_screen.hpp"
#include "firmware_update_screen.hpp"
#include "info_screen.hpp"
#include "logging_screen.hpp"
#include "orientation_screen.hpp"
#include "remote_binding.hpp"
#include "screen_helpers.hpp"
#include "settings_screen.hpp"
#include "signal_picker_screen.hpp"
#include "sniffer_screen.hpp"
#include "theme_picker_screen.hpp"
#include "vehicle_binding.hpp"
#include "warning_config_screen.hpp"
#include "wifi_indicator.hpp"
#include "wireless_setup_screen.hpp"

#include <lvgl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef ARDUINO
    #include <Arduino.h>
#endif

namespace
{
    constexpr uint16_t LCD_HORZ = 480;
    constexpr uint16_t LCD_VERT = 320;

    constexpr uint32_t CAN_BAUD = 500000;

    /**
     * Turns on and off signal logging capability. Set by FEATURE_LOGGING in
     * platformio.ini file.
     */
    constexpr bool LOGGING_AVAILABLE = FEATURE_LOGGING != 0;

    // Baudrate for Teensy<->ESP32-C3 comms.
    constexpr uint32_t REMOTE_SERIAL_BAUD = 115200;

    // 20Hz is a good balance between display response and redraw load
    constexpr uint32_t INFO_SCREEN_REFRESH_MS = 50;


    // Syncing cycle time between core::SignalPoller and displayed signals.
    constexpr uint32_t ACTIVE_SIGNAL_SYNC_MS = 500;

    // How often to update display brightess in auto mode (~4% setps).
    constexpr uint32_t AUTO_BRIGHTNESS_PERIOD_MS = 40;

    /**
     * How often LVGL polls the touch driver.
     *
     * Default is LV_DEF_REFR_PERIOD (20ms), which could cause input delays of
     * up to 20ms and messes up dragging inputs.
     *
     * 10ms reduces worst-case input delays and improves dragging/sliding touch
     * inputs.
     */
    constexpr uint32_t TOUCH_POLL_MS              = 10;
    constexpr uint32_t WIRELESS_SCREEN_REFRESH_MS = 500;

    // How often the firmware status bar is updated.
    constexpr uint32_t FIRMWARE_UPDATE_REFRESH_MS = 200;

    /**
     * How long new firmware must run without failure before it is considered to
     * be "good". Old firmware is kept as a fallback until this point
     * (platform_firmware_healthy()).
     */
    constexpr uint32_t FIRMWARE_HEALTHY_AFTER_MS = 10 * 1000;

    constexpr uint32_t LOGGING_SCREEN_REFRESH_MS = 1000;

    /**
     * How often the logger checks for new values (keep at < 0.5 *
     * LOG_MIN_INTERVAL_MS for sampling consistency).
     */
    constexpr uint32_t LOG_SAMPLE_PERIOD_MS = 25;

#ifndef DRAW_BUF_DIVISOR
    #define DRAW_BUF_DIVISOR 10
#endif

// Size of core::Logger log ring, in chunks.
#ifndef LOG_CHUNK_COUNT
    #define LOG_CHUNK_COUNT core::CHUNK_COUNT
#endif
    alignas(4) uint16_t s_draw_buf_1[(LCD_HORZ * LCD_VERT) / DRAW_BUF_DIVISOR];
    alignas(4) uint16_t s_draw_buf_2[(LCD_HORZ * LCD_VERT) / DRAW_BUF_DIVISOR];

    /**
     * Stores all objects that are used during the entire lifetime of this app.
     * All objects that need to be linked together are linked in the
     * constructor.
     */
    struct Composition
    {
            core::ConfigStore  config_store;
            core::SignalStore  signal_store;
            core::UdsClient    uds_client;
            core::SignalPoller uds_poller;
            core::Scheduler    scheduler;
            core::Logger       logger;

            remote::server::RemoteConfigServer  remote_server;
            remote::server::RemoteConfigLink    remote_link;
            remote::server::RemoteApController  remote_ap;
            remote::server::RemoteOtaController remote_ota;

            gui::VehicleBinding vehicle_binding;
            gui::RemoteBinding  remote_binding;

            gui::InfoScreen           info_screen;
            gui::LoggingScreen        logging_screen;
            gui::ConfiguratorScreen   configurator_screen;
            gui::SignalPickerScreen   signal_picker_screen;
            gui::WarningConfigScreen  warning_screen;
            gui::SettingsScreen       settings_screen;
            gui::ThemePickerScreen    theme_picker_screen;
            gui::OrientationScreen    orientation_screen;
            gui::WirelessSetupScreen  wireless_setup_screen;
            gui::FirmwareUpdateScreen firmware_update_screen;
            gui::WifiIndicator        wifi_indicator;
            // Only built/used in CAN sniffer debug/dev modes.
            gui::SnifferScreen sniffer_screen;

            const char *signal_names[core::SIGNAL_CATALOG_COUNT];
            uint16_t    signal_ids[core::SIGNAL_CATALOG_COUNT];
            bool        signal_is_state[core::SIGNAL_CATALOG_COUNT];

            FLASHMEM explicit Composition(Platform &platform)
                : config_store(platform.config_store)
                , uds_client(platform.can, core::UDS_ECUS, core::UDS_ECU_COUNT)
                , uds_poller(uds_client, platform.clock)
                , scheduler(platform.clock)
                , logger(
                      platform.storage, core::CHUNK_SIZE_BYTES, LOG_CHUNK_COUNT)
                , remote_server(config_store, signal_store)
                , remote_link(platform.serial, remote_server)
                , remote_ap(remote_link, platform.clock)
                , remote_ota(remote_link)
                , vehicle_binding(signal_store, config_store)
                , remote_binding(remote_ap, remote_ota)
            {
                for (uint16_t i = 0; i < core::SIGNAL_CATALOG_COUNT; i++)
                {
                    signal_names[i] = core::SIGNAL_CATALOG[i].name;
                    signal_ids[i]   = core::SIGNAL_CATALOG[i].id;
                    signal_is_state[i]
                        = core::signal_is_state(core::SIGNAL_CATALOG[i]);
                }
            }
    };

    Composition &composition()
    {
#if defined(ARDUINO_ARCH_ESP32)
        // Use PSRAM on S3 to make room for WiFi.
        static Composition &instance = psram_new<Composition>(platform_get());
#else
        static Composition instance(platform_get());
#endif
        return instance;
    }

    // Working copy of THEME_DEFAULT.
    gui::Theme &runtime_theme()
    {
        static gui::Theme instance = gui::THEME_DEFAULT;
        return instance;
    }

    // Current active display orientation. Updated on boot.
    core::LayoutOrientation &active_orientation()
    {
        static core::LayoutOrientation instance
            = core::LayoutOrientation::Horizontal;
        return instance;
    }

    gui::LayoutOrientation to_gui_orientation(
        core::LayoutOrientation orientation)
    {
        return orientation == core::LayoutOrientation::Vertical
                   ? gui::LayoutOrientation::Vertical
                   : gui::LayoutOrientation::Horizontal;
    }

    core::LayoutOrientation to_core_orientation(
        gui::LayoutOrientation orientation)
    {
        return orientation == gui::LayoutOrientation::Vertical
                   ? core::LayoutOrientation::Vertical
                   : core::LayoutOrientation::Horizontal;
    }

    DisplayOrientation to_display_orientation(
        gui::LayoutOrientation orientation)
    {
        return orientation == gui::LayoutOrientation::Vertical
                   ? DisplayOrientation::Portrait
                   : DisplayOrientation::Landscape;
    }

    bool &flipped_for(core::Settings         &settings,
                      core::LayoutOrientation orientation)
    {
        return orientation == core::LayoutOrientation::Vertical
                   ? settings.flipped_vertical
                   : settings.flipped_horizontal;
    }

    /*==========================================================================
     * Backlight Blanking
     *
     * Turn off the display while LVGL is initializing (boot-up, restarts, etc)
     * to reduce white display flashes.
     *
     * - Boot: Each panel holds garbage data until LVGL fully initializes.
     * - Accent Color Change: Redraws every screen, white flash when complete.
     *
     * BOOT is considered complete after a set number of completed render
     * passes.
     *
     * A REBUILD is considered complete when the SettingsScreen stops updating,
     * since that screen is static when fully rendered.
     *========================================================================*/

    // Number of render passes after boot.
    constexpr uint8_t BOOT_SETTLE_PASSES = 3;

    // How long screen must be static for after rebuild.
    constexpr uint32_t BACKLIGHT_QUIET_MS = 100;

    // Fallback value to turn backlight back on regardless of above criteria.
    constexpr uint32_t BACKLIGHT_SETTLE_MAX_MS = 750;

    // How often the watchdog above runs.
    constexpr uint32_t BACKLIGHT_WATCH_POLL_MS = 25;

    enum class BacklightState
    {
        Live,               // lit, at backlight_pct()
        AwaitingBootPasses, // Waiting for boot or rebuild
        Blanked,            // off, transition not complete
        Settling,           // off, waiting for rendering to stop
    };

    BacklightState &backlight_state()
    {
        // Starts in boot
        static BacklightState state = BacklightState::AwaitingBootPasses;
        return state;
    }

    /**
     * When display_flush_cb() last ran. This is updated every flush.
     */
    uint32_t &last_flush_ms()
    {
        static uint32_t ms = 0;
        return ms;
    }

    /**
     * Completed render passes seen since boot, capped by BOOT_SETTLE_PASSES.
     */
    uint8_t &boot_passes()
    {
        static uint8_t passes = 0;
        return passes;
    }

    /**
     * The repeating watchdog, live while the panel is dark.
     */
    lv_timer_t *&backlight_settle_timer()
    {
        static lv_timer_t *timer = nullptr;
        return timer;
    }

    /**
     * When the current Settling wait began.
     */
    uint32_t &settle_started_ms()
    {
        static uint32_t ms = 0;
        return ms;
    }

    /**
     * The brightness the panel returns to once it's lit again. Set from saved
     * mode value in setup().
     */
    uint8_t &backlight_pct()
    {
        static uint8_t pct = 100;
        return pct;
    }

    /**
     * Current backlight value, either the saved Settings::brightness_mode
     * value, temporary setting from SettingsScreen, or live preview from phone
     * configurator. Changes via set_live_brightness_mode().
     */
    core::BrightnessMode &live_brightness_mode()
    {
        static core::BrightnessMode mode = core::BrightnessMode::Day;
        return mode;
    }

    /**
     * Current position of brightness slider in Auto mode.
     */
    uint8_t &live_auto_pct()
    {
        static uint8_t pct = core::AUTO_BRIGHTNESS_NEUTRAL;
        return pct;
    }

    core::AutoBrightness &auto_brightness()
    {
        static core::AutoBrightness auto_level;
        return auto_level;
    }

    FLASHMEM uint8_t mode_slider_pct(const core::Settings &settings,
                                     core::BrightnessMode  mode)
    {
        switch (mode)
        {
            case core::BrightnessMode::Night:
                return settings.night_brightness;
            case core::BrightnessMode::Auto:
                return settings.auto_brightness_pct;
            case core::BrightnessMode::Day:
            default:
                return settings.day_brightness;
        }
    }

    /**
     * Sets the backlight brightness. Does not modify brightness unless the
     * backlight is on.
     */
    void apply_backlight(uint8_t pct)
    {
        backlight_pct() = pct;
        if (backlight_state() == BacklightState::Live)
        {
            platform_get().display.set_backlight(pct);
        }
    }

    /**
     * Turns the backlight back on to the set value. Removes the backlight
     * watchdog in the process.
     */
    void light_backlight()
    {
        backlight_state() = BacklightState::Live;
        platform_get().display.set_backlight(backlight_pct());

        if (backlight_settle_timer() != nullptr)
        {
            lv_timer_t *timer        = backlight_settle_timer();
            backlight_settle_timer() = nullptr;
            lv_timer_delete(timer);
        }
    }

    /**
     * Watchdog callback while the backlight is off. Handles the "quite test"
     * for rebuilds, as well as the fallback time.
     */
    void backlight_watch_cb(lv_timer_t *timer)
    {
        (void)timer;
        if (backlight_state() == BacklightState::Live)
        {
            return;
        }

        uint32_t now = platform_get().clock.millis();
        if (now - settle_started_ms() >= BACKLIGHT_SETTLE_MAX_MS)
        {
            light_backlight(); // signal never arrived --> backstop
            return;
        }

        if (backlight_state() == BacklightState::Settling
            && now - last_flush_ms() >= BACKLIGHT_QUIET_MS)
        {
            light_backlight();
        }
    }

    /**
     * Starts (or restarts) backlight off period. Records start time and starts
     * watchdog.
     *
     * This is safe to call from inside of display_flush_cb().
     */
    void begin_backlight_wait()
    {
        settle_started_ms() = platform_get().clock.millis();
        if (backlight_settle_timer() == nullptr)
        {
            backlight_settle_timer() = lv_timer_create(
                backlight_watch_cb, BACKLIGHT_WATCH_POLL_MS, nullptr);
        }
    }

    /**
     * Turns off the backlight.
     */
    void blank_backlight()
    {
#if STRESS_TEST
        /**
         * Bench stress builds leave the panel lit through the theme rebuild so
         * the transition itself can be watched. settings_screen_loaded_cb is a
         * no-op unless the state is Blanked, so skipping this leaves nothing
         * dangling.
         */
        return;
#endif
        backlight_state() = BacklightState::Blanked;
        platform_get().display.set_backlight_off();
        begin_backlight_wait();
    }

    void display_flush_cb(lv_display_t    *disp,
                          const lv_area_t *area,
                          uint8_t         *px_map)
    {
        /**
         * One render pass reaches here as several flush() calls (one per band
         * in partial mode, one per invalidated area in direct mode) and
         * lv_display_flush_is_last() marks the one that completes it.
         * flush_end() lets a display that holds its push back (DashS3Display)
         * send the whole pass as one transfer.
         */
        bool last = lv_display_flush_is_last(disp);
        platform_get().display.flush(
            area->x1,
            area->y1,
            area->x2,
            area->y2,
            reinterpret_cast<const uint16_t *>(px_map));
        if (last)
        {
            platform_get().display.flush_end();
        }
        lv_display_flush_ready(disp);

        last_flush_ms() = platform_get().clock.millis();

        // Counts completed passes
        if (backlight_state() == BacklightState::AwaitingBootPasses && last)
        {
            if (++boot_passes() >= BOOT_SETTLE_PASSES)
            {
                light_backlight();
            }
        }
    }

    void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
    {
        (void)indev;

        // Also handles the simulator's SDL event queue (window close, etc).
        TouchPoint point {};
        bool       pressed = platform_get().touch.read(point);

        data->point.x = point.x;
        data->point.y = point.y;
        data->state
            = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    }

    uint32_t tick_cb()
    {
        return platform_get().clock.millis();
    }

    /**
     * core::SignalPoller holds a full screen of panels' worth of signals, which
     * matches what core::Config::priorities[] can describe, plus Dim Ctrl for
     * Auto brightness. If one grows past the other, sync_active_signals() below
     * would silently stop asking for the signals past the cut.
     */
    static_assert(core::SignalPoller::MAX_ACTIVE_SIGNALS
                      >= core::MAX_PANELS + 1,
                  "SignalPoller cannot hold every displayable panel");

    /**
     * Points SignalPoller at the active signals shown on the display (this also
     * includes Dim Ctrl when in Auto brightness mode).
     *
     * set_active() returns immediately when the list has not changed, so it can
     * be called both from callbacks (on config-change) and periodically.
     */
    void sync_active_signals()
    {
        Composition        &app = composition();
        const core::Config &cfg = app.config_store.get();

        uint8_t count = cfg.settings.num_panels;
        if (count > core::MAX_PANELS)
        {
            count = core::MAX_PANELS;
        }

        uint16_t ids[core::MAX_PANELS + 1];
        for (uint8_t i = 0; i < count; i++)
        {
            ids[i] = cfg.priorities[i].signal_id;
        }
        if (live_brightness_mode() == core::BrightnessMode::Auto)
        {
            ids[count++] = core::AutoBrightness::DIM_SIGNAL_ID;
        }

        app.uds_poller.set_active(ids, count);
    }

    /**
     * Switches the backlight mode used.
     */
    FLASHMEM void set_live_brightness_mode(core::BrightnessMode mode,
                                           uint8_t              slider_pct)
    {
        bool entering_auto     = mode == core::BrightnessMode::Auto
                                 && live_brightness_mode() != mode;
        live_brightness_mode() = mode;
        if (mode != core::BrightnessMode::Auto)
        {
            apply_backlight(slider_pct);
        }
        else
        {
            live_auto_pct() = slider_pct;
            if (entering_auto)
            {
                auto_brightness().start(backlight_pct(),
                                        platform_get().clock.millis());
            }
        }
        sync_active_signals();
    }

    /**
     * Auto brightness handler. Moves the backlight brightness towards the
     * cluster's brightness level (or Day level as fallback). Jumps directly to
     * correct value if backlight is off.
     */
    FLASHMEM void auto_brightness_task(void *ctx)
    {
        (void)ctx;
        if (live_brightness_mode() != core::BrightnessMode::Auto)
        {
            return;
        }

        Composition     &app = composition();
        static const int dim_idx
            = core::signal_table_find(core::AutoBrightness::DIM_SIGNAL_ID);
        uint8_t pct = auto_brightness().update(
            app.signal_store.get_at(dim_idx), // no data if not compiled
            core::AutoBrightness::shift_for(live_auto_pct()),
            app.config_store.get().settings.day_brightness,
            platform_get().clock.millis(),
            backlight_state() != BacklightState::Live);
        if (pct != backlight_pct())
        {
            apply_backlight(pct);
        }
    }

    void sync_active_signals_task(void *ctx)
    {
        (void)ctx;
        sync_active_signals();
    }

    void refresh_info_screen_task(void *ctx)
    {
        (void)ctx;
        composition().info_screen.refresh();
    }

    /**
     * Single shared task to gather samples of all logged signals.
     */
    void logging_sample_task(void *ctx)
    {
        (void)ctx;
        Composition &app = composition();

        // Pauses during firmware updates.
        if (app.remote_ota.state() != remote::server::OtaState::Idle)
        {
            return;
        }

        app.logger.sample(app.signal_store,
                          app.config_store.get(),
                          platform_get().clock.millis());
    }

    void on_uds_response(void          *ctx,
                         uint8_t        ecu,
                         uint8_t        byte1,
                         uint8_t        byte2,
                         const uint8_t *payload,
                         uint8_t        len)
    {
        (void)ctx;
        composition().signal_store.on_uds_response(
            ecu, byte1, byte2, payload, len, platform_get().clock.millis());

        // Stops flow-control loop so next request can be sent.
        composition().uds_poller.on_response(ecu, byte1, byte2);
    }

    /**
     * A rejection still ends the request it rejects, so handing these to the
     * poller is what stops a DID the ECU refuses from costing a full response
     * timeout every time it comes due.
     */
    void on_uds_negative_response(void   *ctx,
                                  uint8_t ecu,
                                  uint8_t service,
                                  uint8_t nrc)
    {
        (void)ctx;
        composition().uds_poller.on_negative_response(ecu, service, nrc);
    }

    /**
     * Whether a revert in progress came from the panel (the AP going down)
     * rather than from the phone.
     */
    bool &reverting_locally()
    {
        static bool local = false;
        return local;
    }

    /**
     * Whether a revert in progress was caused by a lost phone connection.
     */
    bool &reverting_for_lost_phone()
    {
        static bool lost = false;
        return lost;
    }

    /**
     * Removes an unsaved preview from phone configuration if it exists. Used
     * when configuration ends without a Save (closed on display, AP timeout).
     */
    FLASHMEM void revert_remote_preview()
    {
        reverting_locally() = true;
        composition().remote_server.revert_preview();
        reverting_locally() = false;
    }

    /**
     * How long a phone configuration session can go without a request before
     * its preview session is ended.
     */
    constexpr uint32_t REMOTE_SESSION_TIMEOUT_MS = 60 * 1000;

    /**
     * When the phone last changed anything.
     */
    uint32_t &remote_last_request_ms()
    {
        static uint32_t ms = 0;
        return ms;
    }

    /**
     * The settings as of the last phone-side change (or the AP coming up).
     */
    core::Settings &remote_last_settings()
    {
        static core::Settings settings {};
        return settings;
    }

    /**
     * The brightness level and mode chosen from the phone configurator.
     */
    core::BrightnessMode &remote_shown_mode()
    {
        static core::BrightnessMode mode = core::BrightnessMode::Day;
        return mode;
    }

    /**
     * Syncs the state of the WiFi indicator.
     */
    FLASHMEM void sync_wifi_indicator()
    {
        Composition &app = composition();
        app.wifi_indicator.set_state(app.remote_ap.state()
                                         == remote::server::ApState::Active,
                                     app.remote_ap.station_count() > 0);
    }

    /**
     * Called when the last device disconnected from the AP. Live preview is
     * stopped and reverts back to the QR code screen.
     */
    FLASHMEM void phone_left()
    {
        Composition &app = composition();
        if (app.remote_server.preview_active())
        {
            // remote_config_event_cb does the navigating.
            reverting_for_lost_phone() = true;
            revert_remote_preview();
            reverting_for_lost_phone() = false;
        }
        else if (lv_screen_active() == app.info_screen.screen())
        {
            app.wireless_setup_screen.open(
                app.remote_binding.build_view_model(),
                app.settings_screen.screen());
        }
    }

    /**
     * Handles async EVT_* messages from the AP and during firware update.
     */
    FLASHMEM void remote_evt_cb(void                     *ctx,
                                remote::protocol::MsgType type,
                                const uint8_t            *payload,
                                uint16_t                  len)
    {
        (void)ctx;
        Composition &app    = composition();
        uint32_t     now    = platform_get().clock.millis();
        uint8_t      phones = app.remote_ap.station_count();
        app.remote_ap.on_event(type, payload, len, now);
        app.remote_ota.on_event(type, payload, len, now);
        sync_wifi_indicator();

        // Only while the AP is still up
        if (phones > 0 && app.remote_ap.station_count() == 0
            && app.remote_ap.state() == remote::server::ApState::Active)
        {
            phone_left();
        }
    }

    /**
     * Registered once at remote::server::AP_IDLE_CHECK_PERIOD_MS via
     * core::Scheduler. No-op unless RemoteApController actually has a
     * timeout to act on.
     */
    FLASHMEM void remote_ap_idle_check_task(void *ctx)
    {
        (void)ctx;
        Composition &app = composition();
        app.remote_ap.tick(platform_get().clock.millis());
        sync_wifi_indicator();

        /**
         * AP timed-out (or is down) with the phone's edits unsaved. Must have
         * stopped while Active, runs once per AP session.
         */
        static bool was_active = false;
        bool active = app.remote_ap.state() == remote::server::ApState::Active;
        if (was_active && !active)
        {
            revert_remote_preview();
            app.remote_ota.decline();
            app.remote_ota.leave();
        }
        was_active = active;

        if (app.remote_server.preview_active()
            && platform_get().clock.millis() - remote_last_request_ms()
                   > REMOTE_SESSION_TIMEOUT_MS)
        {
            reverting_for_lost_phone() = true;
            revert_remote_preview();
            reverting_for_lost_phone() = false;
        }
    }

    gui::PanelViewModel view_model_builder(void *ctx, uint8_t rank)
    {
        auto *binding = static_cast<gui::VehicleBinding *>(ctx);
        return binding->build_view_model(rank);
    }

    /**
     * While the phone holds an unsaved preview, the dashboard shows the phone's
     * edits instead of something to edit locally. Any tap or swipe exits the
     * preview screen.
     */
    FLASHMEM __attribute__((noinline)) bool divert_to_wireless_if_previewing()
    {
        Composition &app = composition();
        if (!app.remote_server.preview_active())
        {
            return false;
        }
        app.wireless_setup_screen.open(app.remote_binding.build_view_model(),
                                       app.settings_screen.screen());
        return true;
    }

    void panel_pressed_cb(void *ctx, uint8_t rank)
    {
        (void)ctx;
        if (divert_to_wireless_if_previewing())
        {
            return;
        }
        const core::Config            &cfg   = composition().config_store.get();
        const core::PrioritizedSignal &panel = cfg.priorities[rank];

        composition().configurator_screen.open(
            rank,
            panel.signal_id,
            panel.units == core::UnitSystem::Metric,
            gui::to_gui_display_mode(panel.display_mode));
    }

    void configurator_done_cb(void            *ctx,
                              uint8_t          rank,
                              uint16_t         signal_id,
                              bool             is_metric,
                              gui::DisplayMode mode)
    {
        (void)ctx;
        composition().vehicle_binding.apply_configurator_change(
            rank,
            signal_id,
            is_metric ? core::UnitSystem::Metric : core::UnitSystem::Imperial,
            mode);
        sync_active_signals();
        composition().info_screen.refresh();
        lv_screen_load(composition().info_screen.screen());
    }

    void configurator_settings_cb(void *ctx, uint8_t rank, uint16_t signal_id)
    {
        (void)ctx;

        const core::Config            &cfg   = composition().config_store.get();
        const core::PrioritizedSignal &panel = cfg.priorities[rank];
        bool is_metric = panel.units == core::UnitSystem::Metric;

        gui::WarningThresholdViewModel vm
            = composition().vehicle_binding.read_warning_thresholds(signal_id,
                                                                    is_metric);
        composition().warning_screen.open(
            signal_id, vm, composition().configurator_screen.screen());
    }

    void configurator_pick_signal_cb(void *ctx, uint16_t current_signal_id)
    {
        (void)ctx;
        composition().signal_picker_screen.open(
            current_signal_id, composition().configurator_screen.screen());
    }

    void signal_picker_done_cb(void *ctx, uint16_t signal_id)
    {
        (void)ctx;
        composition().configurator_screen.set_selected_signal(signal_id);
    }

    void warning_done_cb(void                                 *ctx,
                         uint16_t                              signal_id,
                         const gui::WarningThresholdViewModel &result)
    {
        (void)ctx;
        composition().vehicle_binding.apply_warning_change(signal_id, result);
    }

    /**
     * Fired immediately on any brightness slider move or mode toggle. Updates
     * backlight value immediately instead of after exiting the Settings screen.
     */
    void settings_preview_brightness_cb(void               *ctx,
                                        gui::BrightnessMode mode,
                                        uint8_t             brightness_pct)
    {
        (void)ctx;
        set_live_brightness_mode(gui::to_core_brightness_mode(mode),
                                 brightness_pct);
    }

    /**
     * Commits all changes made in the Settings screen to the saved config.
     * Should be called whenever the Settings screen is exited.
     */
    void settings_commit_cb(void               *ctx,
                            uint8_t             day_brightness_pct,
                            uint8_t             night_brightness_pct,
                            uint8_t             auto_brightness_pct,
                            gui::BrightnessMode brightness_mode,
                            uint8_t             num_panels)
    {
        (void)ctx;

        // New backlight value is updated when modified, don't need to save.

        core::Settings &settings = composition().config_store.get().settings;

        // Screen orientation has its own handler.

        settings.day_brightness      = day_brightness_pct;
        settings.night_brightness    = night_brightness_pct;
        settings.auto_brightness_pct = auto_brightness_pct;
        settings.brightness_mode
            = gui::to_core_brightness_mode(brightness_mode);
        settings.num_panels = num_panels;
        composition().config_store.save();
        sync_active_signals();
    }

    void settings_done_cb(void *ctx)
    {
        (void)ctx;

        composition().info_screen.rebuild(
            composition().config_store.get().settings.num_panels,
            to_gui_orientation(active_orientation()));
        lv_screen_load(composition().info_screen.screen());
    }

    FLASHMEM void settings_pick_orientation_cb(void *ctx)
    {
        (void)ctx;
        Composition &app = composition();
        // Use active_orientation instead of settings.orientation until reboot
        app.orientation_screen.open(to_gui_orientation(active_orientation()),
                                    app.settings_screen.screen());
    }

    /**
     * Fired when Confirm is pressed on the Orientation screen's popup. Reboots
     * display in order for change to take affect (can't change vertical and
     * horizontal resolution live).
     */
    FLASHMEM void orientation_layout_confirm_cb(
        void *ctx, gui::LayoutOrientation orientation)
    {
        (void)ctx;
        core::Settings &settings = composition().config_store.get().settings;
        settings.orientation     = to_core_orientation(orientation);

        settings.open_orientation_on_boot = true;
        composition().config_store.save();

        platform_get().display.set_backlight_off();
        platform_restart();
    }

    /**
     * Indicates 180 degree rotation.
     */
    bool &panel_flipped()
    {
        static bool instance = false;
        return instance;
    }

    /**
     * Display can be flipped live since resolution values are not updated.
     */
    FLASHMEM void apply_panel_flip(bool flipped)
    {
        panel_flipped() = flipped;

        blank_backlight();

        DisplayOrientation orientation
            = to_display_orientation(to_gui_orientation(active_orientation()));
        platform_get().display.set_orientation(orientation, flipped);
        platform_get().touch.set_orientation(orientation, flipped);

        lv_obj_invalidate(lv_screen_active());
        lv_refr_now(nullptr);

        if (backlight_state() == BacklightState::Blanked)
        {
            backlight_state() = BacklightState::Settling;
        }
    }

    /**
     * Fired on every tap of OrientationScreen's Rotate button.
     */
    FLASHMEM void orientation_rotate_cb(void *ctx)
    {
        (void)ctx;
        core::Settings &settings = composition().config_store.get().settings;

        bool &flipped = flipped_for(settings, active_orientation());
        flipped       = !flipped;
        composition().config_store.save();
        apply_panel_flip(flipped);
    }

    /**
     * Snapshot of all information shown on the Logging screen. This information
     * is pulled from the Logger and the active Storage medium.
     */
    gui::LoggingViewModel build_logging_view_model()
    {
        Composition &app     = composition();
        IStorage    &storage = platform_get().storage;

        gui::LoggingViewModel vm;
        vm.recording     = app.config_store.get().settings.logging_enabled;
        vm.storage_ready = app.logger.is_ready();
        vm.log_count     = app.logger.log_count();
        // Whole minutes without hour rollover.
        vm.total_logged_min    = app.logger.total_logged_ms() / 60000u;
        vm.ring_capacity_bytes = app.logger.ring_capacity_bytes();
        vm.used_bytes          = app.logger.used_bytes();

        // This is the only place platform::StorageMedium is translated for gui/
        const char *label = "Unknown";
        switch (storage.medium())
        {
            case StorageMedium::Flash:
                label = "Flash";
                break;
            case StorageMedium::SdCard:
                label = "SD Card";
                break;
            case StorageMedium::HostDirectory:
                label = "Simulated";
                break;
        }
        strncpy(vm.storage_label, label, gui::LOGGING_STORAGE_LABEL_LEN - 1);
        vm.storage_label[gui::LOGGING_STORAGE_LABEL_LEN - 1] = '\0';

        return vm;
    }

    /**
     * Fired when Logging screen's toggle is pressed.
     */
    void logging_toggle_cb(void *ctx, bool enabled)
    {
        (void)ctx;
        Composition &app = composition();

        app.config_store.get().settings.logging_enabled = enabled;
        app.config_store.save();
        app.info_screen.set_logging_active(enabled && app.logger.is_ready());
    }

    /**
     * Erases all stored logs.
     */
    FLASHMEM __attribute__((noinline)) void erase_logs()
    {
        platform_hang_watchdog(false);
        composition().logger.erase();
        platform_hang_watchdog(true);
    }

    /**
     * Fired when Logging screen's erase popup is confirmed. Stops log recording
     * first before erasing, the refreshes the screen to update the logging
     * stats.
     */
    void logging_erase_cb(void *ctx)
    {
        (void)ctx;
        Composition &app = composition();

        if (app.config_store.get().settings.logging_enabled)
        {
            app.config_store.get().settings.logging_enabled = false;
            app.config_store.save();
            app.info_screen.set_logging_active(false);
        }

        erase_logs();
        app.logging_screen.refresh(build_logging_view_model());
    }

    /**
     * Updates capture count and total recorded minutes.
     */
    void refresh_logging_screen_task(void *ctx)
    {
        (void)ctx;
        Composition &app = composition();
        if (lv_screen_active() == app.logging_screen.screen())
        {
            app.logging_screen.refresh(build_logging_view_model());
        }
    }

#ifdef ARDUINO
    /**
     * Downloads logs from display over USB. Stops all other actions while
     * downloading.
     */
    FLASHMEM void handle_log_command(const char *cmd, size_t len)
    {
        if (len == 7 && memcmp(cmd, "LOGDUMP", 7) == 0)
        {
            platform_hang_watchdog(false);

            IStorage &storage = platform_get().storage;
            for (uint16_t i = 0; i < LOG_CHUNK_COUNT; i++)
            {
                char path[core::CHUNK_PATH_LEN];
                core::chunk_path(i, path);
                if (!storage.open(path, StorageFileMode::Read))
                {
                    continue; //
                }

                uint8_t buf[256];
                size_t  n;
                while ((n = storage.read(buf, sizeof(buf))) > 0)
                {
                    Serial.write(buf, n);
                }
                storage.close();
            }

            platform_hang_watchdog(true);
        }
        else if (len == 8 && memcmp(cmd, "LOGCLEAR", 8) == 0)
        {
            erase_logs();
        }
        else if (len == 9 && memcmp(cmd, "LOGSTATUS", 9) == 0)
        {
            core::Logger &logger = composition().logger;
            Serial.print("ready=");
            Serial.print(logger.is_ready() ? 1 : 0);
            Serial.print(" session=");
            Serial.print(logger.session_id());
            Serial.print(" chunk=");
            Serial.print(logger.current_chunk_index());
            Serial.print(" capturing=");
            Serial.print(logger.is_capturing() ? 1 : 0);
            Serial.print(" logs=");
            Serial.print(logger.log_count());
            Serial.print(" recorded_ms=");
            Serial.println(logger.total_logged_ms());
        }
    }

    /*==========================================================================
     * CAN sniffer mode
     *
     * Lets tools/monitor use this dash as its USB CAN sniffer, in place of
     * the standalone env:can_sniffer board. Never entered on its own: the
     * host asks (SNIFFREQ), the panel asks the driver (Cancel/Start popup),
     * and only Start changes anything. While active the dashboard is
     * paused outright, and the panel shows SnifferScreen instead. Stop on the
     * panel, SNIFFEND from the host, or the host closing the port all end it
     * the same way. Rebooting the display reverts back to standard dash
     * function.
     *
     * Host line protocol, on top of the LOG* commands and SLCAN:
     *
     *   SNIFFREQ  -> SNIFFWAIT at once when the popup goes up, then
     *                SNIFFOK (confirmed, or already active)
     *                SNIFFNO (declined on the panel, or timed out)
     *                SNIFFBUSY (panel isn't on the gauges -- in a menu)
     *   SNIFFEND  -> CR; leaves sniffer mode (or withdraws a pending ask)
     *   SNIFFSTOP <- sent unasked when Stop is tapped on the panel
     *
     * SLCAN commands are answered only while active, BELL otherwise.
     *========================================================================*/

    constexpr uint32_t SNIFF_CONFIRM_TIMEOUT_MS = 10000;
    constexpr uint32_t SNIFF_SCREEN_REFRESH_MS  = 500;
    constexpr uint32_t SNIFF_HOST_GONE_MS       = 250;

    enum class SniffState : uint8_t
    {
        Off,
        Pending, // popup up, waiting on the driver
        Active
    };

    /**
     * SLCAN's bus/serial side for the dash (ICanBus's sniff_* hooks and USB
     * port).
     */
    class DashSniffPort : public core::slcan::IPort
    {
        public:
            FLASHMEM bool open(uint32_t baud, bool listen_only) override
            {
                return platform_get().can.sniff_begin(baud, listen_only);
            }

            FLASHMEM void close() override
            {
                platform_get().can.sniff_end();
            }

            FLASHMEM void transmit(const SniffFrame &frame) override
            {
                platform_get().can.sniff_send(frame);
            }

            FLASHMEM void write(const char *data, size_t len) override
            {
                Serial.write(reinterpret_cast<const uint8_t *>(data), len);
            }
    };

    DashSniffPort        s_sniff_port;
    core::slcan::Session s_sniff_session(s_sniff_port);

    SniffState s_sniff_state      = SniffState::Off;
    lv_obj_t  *s_sniff_popup      = nullptr;
    lv_obj_t  *s_sniff_ring       = nullptr; // popup's countdown
    uint32_t   s_sniff_pending_ms = 0;

    // frames/s, sampled at SNIFF_SCREEN_REFRESH_MS
    uint32_t s_sniff_rate_ms = 0;
    uint32_t s_sniff_rate_rx = 0;

    // When `Serial` last read true
    uint32_t s_sniff_host_ms = 0;

    FLASHMEM void usb_reply(const char *text)
    {
        Serial.print(text);
        Serial.write(core::slcan::CR);
    }

    FLASHMEM void close_sniff_popup()
    {
        if (s_sniff_popup != nullptr)
        {
            lv_msgbox_close_async(s_sniff_popup);
            s_sniff_popup = nullptr;
            s_sniff_ring  = nullptr;
        }
    }

    FLASHMEM void decline_sniff()
    {
        close_sniff_popup();
        s_sniff_state = SniffState::Off;
        usb_reply("SNIFFNO");
    }

    FLASHMEM void sniff_stop_cb(void *ctx);

    FLASHMEM void enter_sniff()
    {
        Composition &app = composition();

        close_sniff_popup();
        s_sniff_session.reset();
        s_sniff_state   = SniffState::Active;
        s_sniff_rate_ms = platform_get().clock.millis();
        s_sniff_rate_rx = 0;

        app.sniffer_screen.create(runtime_theme(), sniff_stop_cb, nullptr);
        lv_screen_load(app.sniffer_screen.screen());

        usb_reply("SNIFFOK");
    }

    FLASHMEM void exit_sniff()
    {
        Composition &app = composition();

        // Closing SLCAN channel calls sniff_end()
        s_sniff_session.reset();
        s_sniff_state = SniffState::Off;

        app.info_screen.refresh();
        lv_screen_load(app.info_screen.screen());
        app.sniffer_screen.destroy();
    }

    FLASHMEM void exit_sniff_async(void *ctx)
    {
        (void)ctx;
        if (s_sniff_state == SniffState::Active)
        {
            exit_sniff();

            // Unprompted to properly notify the host.
            usb_reply("SNIFFSTOP");
        }
    }

    /**
     * Fires from inside the Stop button's own click handler, which is deleted
     * by exit_sniff().
     */
    FLASHMEM void sniff_stop_cb(void *ctx)
    {
        (void)ctx;
        lv_async_call(exit_sniff_async, nullptr);
    }

    FLASHMEM void sniff_confirm_cb(lv_event_t *e)
    {
        (void)e;
        if (s_sniff_state == SniffState::Pending)
        {
            enter_sniff();
        }
    }

    FLASHMEM void sniff_cancel_cb(lv_event_t *e)
    {
        (void)e;
        if (s_sniff_state == SniffState::Pending)
        {
            decline_sniff();
        }
    }

    FLASHMEM void request_sniff()
    {
        Composition &app = composition();

        if (s_sniff_state == SniffState::Active)
        {
            usb_reply("SNIFFOK"); // a reconnecting host -- already on
            return;
        }
        if (s_sniff_state == SniffState::Pending)
        {
            return; // the popup's already asking
        }

        /**
         * Only from the main screen, so any in-progress settings or
         * configuration changes are not lost.
         */
        if (lv_screen_active() != app.info_screen.screen())
        {
            usb_reply("SNIFFBUSY");
            return;
        }

        gui::ConfirmPopup popup
            = gui::create_confirm_popup(runtime_theme(),
                                        "Start CAN sniffer?",
                                        "Gauges will pause.",
                                        "Start");
        lv_obj_add_event_cb(
            popup.confirm_btn, sniff_confirm_cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_add_event_cb(
            popup.cancel_btn, sniff_cancel_cb, LV_EVENT_CLICKED, nullptr);

        s_sniff_popup = popup.mbox;
        s_sniff_ring  = gui::add_popup_countdown(
            popup, runtime_theme(), SNIFF_CONFIRM_TIMEOUT_MS / 100);
        s_sniff_state      = SniffState::Pending;
        s_sniff_pending_ms = platform_get().clock.millis();
        s_sniff_host_ms    = s_sniff_pending_ms;

        usb_reply("SNIFFWAIT");
    }

    FLASHMEM void refresh_sniffer_screen(uint32_t now)
    {
        SniffStats stats   = platform_get().can.sniff_stats();
        uint32_t   elapsed = now - s_sniff_rate_ms;

        gui::SnifferViewModel vm;
        vm.channel = !s_sniff_session.is_open() ? gui::SnifferChannel::Closed
                     : s_sniff_session.is_listen_only()
                         ? gui::SnifferChannel::ListenOnly
                         : gui::SnifferChannel::Normal;
        vm.frames_per_sec
            = elapsed == 0 ? 0 : (stats.rx - s_sniff_rate_rx) * 1000u / elapsed;
        vm.total_frames   = stats.rx;
        vm.dropped_frames = stats.dropped;
        composition().sniffer_screen.refresh(vm);

        s_sniff_rate_ms = now;
        s_sniff_rate_rx = stats.rx;
    }

    /**
     * Runs once per-loop while active. Sends as many buffered frames to USB as
     * possible without blocking.
     */
    FLASHMEM void pump_sniff()
    {
        if (!s_sniff_session.is_open())
        {
            return;
        }

        ICanBus   &can = platform_get().can;
        SniffFrame frame;
        while (Serial.availableForWrite()
                   >= static_cast<int>(core::slcan::ENCODED_MAX)
               && can.sniff_read(frame))
        {
            char   line[core::slcan::ENCODED_MAX];
            size_t n = core::slcan::encode(
                frame, s_sniff_session.timestamps(), line);
            Serial.write(reinterpret_cast<const uint8_t *>(line), n);
        }
    }

    /**
     * True once the host has been gone for SNIFF_HOST_GONE_MS. The delay is
     * needed because Teensy's `Serial` reads false for 15 ms after any DTR/RTS
     * change, and opening the port causes one. Without it, a SNIFFREQ sent
     * right after opening would be declined before the popup was drawn.
     */
    FLASHMEM bool host_gone(uint32_t now)
    {
        if (Serial)
        {
            s_sniff_host_ms = now;
            return false;
        }
        return now - s_sniff_host_ms >= SNIFF_HOST_GONE_MS;
    }

    /**
     * Runs one pass of sniffer mode: the confirmation popup's countdown
     * while Pending, or forwarding CAN frames to the host while Active.
     * loop() only calls this when the state isn't Off, so normal driving
     * costs one comparison.
     *
     * noinline because loop() is the only caller and runs from ITCM: GCC
     * would otherwise inline this there, undoing FLASHMEM.
     *
     * @returns True while sniffing, telling loop() to skip the dashboard.
     */
    FLASHMEM __attribute__((noinline)) bool sniff_tick()
    {
        uint32_t now = platform_get().clock.millis();

        if (s_sniff_state == SniffState::Pending)
        {
            if (host_gone(now)
                || now - s_sniff_pending_ms >= SNIFF_CONFIRM_TIMEOUT_MS)
            {
                decline_sniff();
            }
            else if (s_sniff_ring != nullptr)
            {
                lv_arc_set_value(
                    s_sniff_ring,
                    (SNIFF_CONFIRM_TIMEOUT_MS - (now - s_sniff_pending_ms))
                        / 100);
            }
            return false;
        }

        // DTR drops when host closes port or cable is disconnected.
        if (host_gone(now))
        {
            exit_sniff();
            return false;
        }

        pump_sniff();

        if (now - s_sniff_rate_ms >= SNIFF_SCREEN_REFRESH_MS)
        {
            refresh_sniffer_screen(now);
        }
        return true;
    }

    FLASHMEM __attribute__((noinline)) void handle_usb_line(const char *cmd,
                                                            size_t      len)
    {
        bool log_cmd = len >= 3 && memcmp(cmd, "LOG", 3) == 0;

        if (len == 8 && memcmp(cmd, "SNIFFREQ", 8) == 0)
        {
            request_sniff();
        }
        else if (len == 8 && memcmp(cmd, "SNIFFEND", 8) == 0)
        {
            if (s_sniff_state == SniffState::Active)
            {
                exit_sniff();
            }
            else if (s_sniff_state == SniffState::Pending)
            {
                close_sniff_popup();
                s_sniff_state = SniffState::Off;
            }
            Serial.write(core::slcan::CR);
        }
        else if (s_sniff_state == SniffState::Active && !log_cmd)
        {
            // LOG* excluded, otherwise "LOGDUMP" would read as SLCAN's 'L'.
            s_sniff_session.handle(cmd, len);
        }
        else if (LOGGING_AVAILABLE && s_sniff_state == SniffState::Off
                 && log_cmd)
        {
            handle_log_command(cmd, len);
        }
        else
        {
            Serial.write(core::slcan::BELL);
        }
    }

    void poll_usb_serial()
    {
        static char   cmd[core::slcan::COMMAND_MAX + 1];
        static size_t cmd_len = 0;

        while (Serial.available() > 0)
        {
            char c = static_cast<char>(Serial.read());
            if (c == '\r' || c == '\n')
            {
                if (cmd_len > 0
                    || (c == '\r' && s_sniff_state == SniffState::Active))
                {
                    handle_usb_line(cmd, cmd_len);
                    cmd_len = 0;
                }
            }
            else if (cmd_len < sizeof(cmd) - 1)
            {
                cmd[cmd_len++] = c;
            }
            else
            {
                cmd_len = 0; // overflow, drop the line.
            }
        }
    }
#endif

    void rebuild_screens_for_theme_change(void *user_data);
    void settings_screen_loaded_cb(lv_event_t *e);

    /**
     * The accent every screen was last built against.
     */
    uint32_t &built_accent()
    {
        static uint32_t accent = 0;
        return accent;
    }

    /**
     * Where a queued rebuild lands.
     */
    enum class RebuildTarget : uint8_t
    {
        Settings,
        Dashboard,
        Wireless, // the QR code, after the phone left
    };

    RebuildTarget &rebuild_target()
    {
        static RebuildTarget target = RebuildTarget::Settings;
        return target;
    }

    bool &rebuild_pending()
    {
        static bool pending = false;
        return pending;
    }

    /**
     * Darkens the panel and queues a rebuild of every screen against the
     * config's current accent.
     */
    FLASHMEM void request_rebuild(RebuildTarget target)
    {
        rebuild_target() = target;
        if (rebuild_pending())
        {
            return;
        }
        rebuild_pending() = true;
        blank_backlight();
        lv_async_call(rebuild_screens_for_theme_change, nullptr);
    }

    void settings_pick_theme_cb(void *ctx)
    {
        (void)ctx;
        Composition &app = composition();
        app.theme_picker_screen.open(
            app.config_store.get().settings.accent_color,
            app.settings_screen.screen());
    }

    void theme_picker_done_cb(void *ctx, uint32_t accent_color)
    {
        (void)ctx;
        runtime_theme().palette.accent = lv_color_hex(accent_color);

        core::Settings &settings = composition().config_store.get().settings;
        settings.accent_color    = accent_color;
        composition().config_store.save();

        request_rebuild(RebuildTarget::Settings);
    }

    /**
     * Other half of blank_backlight() when called from theme_picker_done_cb().
     * Fires on the rebuilt Settings screen once it has finished loading
     * (including slide-down animation), and the display stops updating.
     */
    void settings_screen_loaded_cb(lv_event_t *e)
    {
        (void)e;
        if (backlight_state() != BacklightState::Blanked)
        {
            return;
        }

        backlight_state() = BacklightState::Settling;
    }

    /**
     * Opens the wireless screen and activates the AP immediately.
     */
    void settings_pick_wireless_cb(void *ctx)
    {
        (void)ctx;
        Composition &app = composition();
        app.remote_binding.activate();
        remote_last_settings() = app.config_store.get().settings;
        remote_shown_mode()    = remote_last_settings().brightness_mode;
        app.wireless_setup_screen.open(app.remote_binding.build_view_model(),
                                       app.settings_screen.screen());
    }

    /**
     * Fired by RemoteConfigServer whenever a phone-side request changes the
     * live config (for example, a live preview, a save, or the end of a live
     * preview session). Updates what is shown on the display to match what is
     * saved in the config.
     *
     * Brightness is set based on the most recent mode and value last chosen on
     * the phone, and is reverted to the last used value if not saved.
     *
     * Orientation changes are applied on next boot. Orientation flips are
     * applied immediately (assuming the change was saved, otherwise it is
     * reverted).
     */
    FLASHMEM void remote_config_event_cb(
        void *ctx, remote::server::RemoteConfigServer::ConfigEvent event)
    {
        (void)ctx;
        using Event = remote::server::RemoteConfigServer::ConfigEvent;

        Composition          &app      = composition();
        const core::Settings &settings = app.config_store.get().settings;
        uint32_t              now      = platform_get().clock.millis();
        app.remote_ap.note_activity(now);
        remote_last_request_ms() = now;

        core::BrightnessMode &shown = remote_shown_mode();
        if (event == Event::Previewed)
        {
            const core::Settings &last = remote_last_settings();
            if (settings.night_brightness != last.night_brightness)
            {
                shown = core::BrightnessMode::Night;
            }
            else if (settings.day_brightness != last.day_brightness)
            {
                shown = core::BrightnessMode::Day;
            }
            else if (settings.auto_brightness_pct != last.auto_brightness_pct)
            {
                shown = core::BrightnessMode::Auto;
            }
            else if (settings.brightness_mode != last.brightness_mode)
            {
                shown = settings.brightness_mode;
            }
        }
        else
        {
            shown = settings.brightness_mode;
        }
        remote_last_settings() = settings;
        set_live_brightness_mode(shown, mode_slider_pct(settings, shown));

        bool flipped = flipped_for(app.config_store.get().settings,
                                   active_orientation());
        if (flipped != panel_flipped())
        {
            apply_panel_flip(flipped);
        }

        /**
         * Phone configurator can rewrite signal priorities and the number of
         * panels, so the SignalPoller needs to be updated.
         */
        sync_active_signals();

        // Set mock values for live preview.
        app.vehicle_binding.set_value_override(
            app.remote_server.preview_values());

        /**
         * Keep the values stored in the Settings screen up-to-date with
         * configured values. Otherwise, changes are overwritten when the
         * Settings screen is exited after phone configuration.
         */
        app.settings_screen.set_values(
            settings.day_brightness,
            settings.night_brightness,
            settings.auto_brightness_pct,
            gui::to_gui_brightness_mode(settings.brightness_mode),
            settings.num_panels,
            settings.accent_color);

        /**
         * Any phone configuration session that ended after an AP disconnect (on
         * purpose or otherwise), reverts back to the QR code screen.
         */
        bool phone_gone
            = reverting_for_lost_phone() || event == Event::PageLeft;
        bool to_dashboard
            = !phone_gone
              && (!reverting_locally()
                  || lv_screen_active() == app.info_screen.screen());
        RebuildTarget target = phone_gone     ? RebuildTarget::Wireless
                               : to_dashboard ? RebuildTarget::Dashboard
                                              : RebuildTarget::Settings;

        app.info_screen.set_preview_banner(app.remote_server.preview_active());

        if (settings.accent_color != built_accent())
        {
            request_rebuild(target);
            return;
        }

        app.info_screen.rebuild(settings.num_panels,
                                to_gui_orientation(active_orientation()));
        app.info_screen.refresh();
        if (target == RebuildTarget::Wireless
            && lv_screen_active() != app.wireless_setup_screen.screen())
        {
            app.wireless_setup_screen.open(
                app.remote_binding.build_view_model(),
                app.settings_screen.screen());
        }
        else if (to_dashboard)
        {
            lv_screen_load(app.info_screen.screen());
        }
    }

    FLASHMEM void wireless_deactivate_cb(void *ctx)
    {
        (void)ctx;
        composition().remote_binding.deactivate();
        revert_remote_preview();
        sync_wifi_indicator();
    }

    void refresh_wireless_screen_task(void *ctx)
    {
        (void)ctx;
        composition().wireless_setup_screen.refresh(
            composition().remote_binding.build_view_model());
    }

    FLASHMEM void firmware_install_cb(void *ctx);
    FLASHMEM void firmware_leave_cb(void *ctx);

    /**
     * Closes update screen.
     */
    FLASHMEM void leave_firmware_update()
    {
        Composition &app = composition();
        if (lv_screen_active() == app.firmware_update_screen.screen())
        {
            app.wireless_setup_screen.open(
                app.remote_binding.build_view_model(),
                app.settings_screen.screen());
        }
        app.firmware_update_screen.destroy();
    }

    FLASHMEM void open_firmware_update_screen()
    {
        Composition &app = composition();
        app.firmware_update_screen.create(runtime_theme(),
                                          firmware_install_cb,
                                          nullptr,
                                          firmware_leave_cb,
                                          nullptr);
        app.firmware_update_screen.open(
            app.remote_binding.build_update_view_model());
    }

    /**
     * Fired by the Install popup. Relay switches app slots and starts the
     * display.
     */
    FLASHMEM void firmware_install_cb(void *ctx)
    {
        (void)ctx;
        Composition &app = composition();
        app.remote_ota.install(platform_get().clock.millis());
        app.firmware_update_screen.refresh(
            app.remote_binding.build_update_view_model());
    }

    /**
     * Fired by the Close (X) button on the Update screen, or by the Canel
     * button on the Install popup.
     */
    FLASHMEM void firmware_leave_cb(void *ctx)
    {
        (void)ctx;
        composition().remote_ota.leave();
        leave_firmware_update();
    }

    /*==========================================================================
     * The "Update firmware?" popup.
     *
     * Same shape as the sniffer's request (request_sniff()): Cancel/Start, and
     * a countdown ring for the automatic decline (OTA_REQUEST_TIMEOUT_MS).
     *========================================================================*/

    lv_obj_t *s_ota_request_popup = nullptr;
    lv_obj_t *s_ota_request_ring  = nullptr; // countdown

    FLASHMEM void close_update_request_popup()
    {
        if (s_ota_request_popup != nullptr)
        {
            lv_msgbox_close_async(s_ota_request_popup);
            s_ota_request_popup = nullptr;
            s_ota_request_ring  = nullptr;
        }
    }

    FLASHMEM void update_request_start_cb(lv_event_t *e)
    {
        (void)e;
        close_update_request_popup();
        composition().remote_ota.accept(platform_get().clock.millis());
        open_firmware_update_screen();
    }

    FLASHMEM void update_request_cancel_cb(lv_event_t *e)
    {
        (void)e;
        close_update_request_popup();
        composition().remote_ota.decline();
    }

    FLASHMEM void open_update_request_popup()
    {
        gui::ConfirmPopup popup = gui::create_confirm_popup(
            runtime_theme(), "Update firmware?", NULL, "Start");
        lv_obj_add_event_cb(popup.confirm_btn,
                            update_request_start_cb,
                            LV_EVENT_CLICKED,
                            nullptr);
        lv_obj_add_event_cb(popup.cancel_btn,
                            update_request_cancel_cb,
                            LV_EVENT_CLICKED,
                            nullptr);
        s_ota_request_popup = popup.mbox;
        s_ota_request_ring  = gui::add_popup_countdown(
            popup,
            runtime_theme(),
            remote::server::OTA_REQUEST_TIMEOUT_MS / 100);
    }

    /**
     * Follows RemoteOtaController through the update request popup, the update
     * screen, and back to the WiFi screen when finished. Also keeps the AP's
     * idle timeout from cutting off update mode (exited with X or
     * OTA_WAIT_TIMEOUT_MS if necessary).
     */
    FLASHMEM void firmware_update_task(void *ctx)
    {
        (void)ctx;
        Composition &app = composition();
        uint32_t     now = platform_get().clock.millis();
        app.remote_ota.tick(now);

        if (app.remote_ota.state() == remote::server::OtaState::Requested)
        {
            if (s_ota_request_popup == nullptr)
            {
                open_update_request_popup();
            }
            else
            {
                uint32_t waited = now - app.remote_ota.state_entered_ms();
                uint32_t left
                    = waited < remote::server::OTA_REQUEST_TIMEOUT_MS
                          ? remote::server::OTA_REQUEST_TIMEOUT_MS - waited
                          : 0;
                lv_arc_set_value(s_ota_request_ring, left / 100);
            }
        }
        else
        {
            // Answered, or timed out (tick() just declined it).
            close_update_request_popup();
        }

        lv_obj_t *screen  = app.firmware_update_screen.screen();
        bool      showing = screen != nullptr && lv_screen_active() == screen;
        if (!app.remote_ota.in_update_mode())
        {
            if (screen != nullptr)
            {
                leave_firmware_update();
            }
            return;
        }

        app.remote_ap.note_activity(now);
        if (showing)
        {
            app.firmware_update_screen.refresh(
                app.remote_binding.build_update_view_model());
        }
        else
        {
            open_firmware_update_screen();
        }
    }

    /**
     * Confirms that the new firmware is good once it has run for
     * FIRMWARE_HEALTHY_AFTER_MS without issue. Until then, any reset rolls the
     * update back.
     */
    FLASHMEM void firmware_health_task(void *ctx)
    {
        (void)ctx;
        if (last_flush_ms() != 0 && platform_update_path_ready())
        {
            platform_firmware_healthy();
        }
    }

    FLASHMEM void close_notice_cb(lv_event_t *e)
    {
        lv_msgbox_close_async(
            static_cast<lv_obj_t *>(lv_event_get_user_data(e)));
    }

    /**
     * Notification that the board is still running old firmware after update
     * attempt.
     */
    FLASHMEM void show_failed_update_notice()
    {
        char failed[FIRMWARE_VERSION_LEN];
        if (!platform_take_failed_update(failed, sizeof(failed)))
        {
            return;
        }

        char body[16 + FIRMWARE_VERSION_LEN];
        snprintf(
            body, sizeof(body), "Still on %s", platform_firmware_version());

        gui::ConfirmPopup popup = gui::create_confirm_popup(
            runtime_theme(), "Update failed", body, "OK");
        lv_obj_set_hidden(popup.cancel_btn, true);
        lv_obj_add_event_cb(
            popup.confirm_btn, close_notice_cb, LV_EVENT_CLICKED, popup.mbox);
    }

    /**
     * Any tap on the main Info screen that isn't on a panel. Only does
     * something during live preview.
     */
    FLASHMEM void info_screen_clicked_cb(lv_event_t *e)
    {
        (void)e;
        // Ignore swipes that started inside a panel.
        if (lv_indev_get_gesture_dir(lv_indev_active()) != LV_DIR_NONE)
        {
            return;
        }
        divert_to_wireless_if_previewing();
    }

    void info_screen_gesture_cb(lv_event_t *e)
    {
        if (lv_event_get_code(e) != LV_EVENT_GESTURE)
        {
            return;
        }

        lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());

        if ((dir == LV_DIR_BOTTOM || dir == LV_DIR_TOP)
            && divert_to_wireless_if_previewing())
        {
            return;
        }

        if (dir == LV_DIR_BOTTOM)
        {
            composition().settings_screen.open();
        }
        else if (LOGGING_AVAILABLE && dir == LV_DIR_TOP)
        {
            Composition &app = composition();
            app.logging_screen.open(build_logging_view_model(),
                                    app.info_screen.screen());
        }
    }

    /**
     * Builds all screens against runtime_themes()'s current vaues and builds
     * the Info screen's panel grid. Called once from setup(), and whenever the
     * accent color changes.
     */
    FLASHMEM void build_screens()
    {
        Composition          &app      = composition();
        const gui::Theme     &theme    = runtime_theme();
        const core::Settings &settings = app.config_store.get().settings;

        built_accent() = settings.accent_color;

        app.info_screen.init(theme,
                             view_model_builder,
                             &app.vehicle_binding,
                             panel_pressed_cb,
                             nullptr);
        app.info_screen.set_logging_active(LOGGING_AVAILABLE
                                           && settings.logging_enabled
                                           && app.logger.is_ready());
        app.info_screen.set_preview_banner(app.remote_server.preview_active());
        app.configurator_screen.init(theme,
                                     app.signal_names,
                                     app.signal_ids,
                                     app.signal_is_state,
                                     core::SIGNAL_CATALOG_COUNT,
                                     configurator_done_cb,
                                     nullptr,
                                     configurator_settings_cb,
                                     nullptr,
                                     configurator_pick_signal_cb,
                                     nullptr);
        app.signal_picker_screen.init(theme,
                                      app.signal_names,
                                      app.signal_ids,
                                      core::SIGNAL_CATALOG_COUNT,
                                      signal_picker_done_cb,
                                      nullptr);
        app.warning_screen.init(theme, warning_done_cb, nullptr);
        app.settings_screen.init(
            theme,
            platform_firmware_version(),
            settings.day_brightness,
            settings.night_brightness,
            settings.auto_brightness_pct,
            gui::to_gui_brightness_mode(settings.brightness_mode),
            settings.num_panels,
            settings.accent_color,
            settings_commit_cb,
            nullptr,
            settings_done_cb,
            nullptr,
            settings_preview_brightness_cb,
            nullptr,
            settings_pick_theme_cb,
            nullptr,
            settings_pick_wireless_cb,
            nullptr,
            settings_pick_orientation_cb,
            nullptr);
        if constexpr (LOGGING_AVAILABLE)
        {
            app.logging_screen.init(
                theme, logging_toggle_cb, nullptr, logging_erase_cb, nullptr);
        }
        app.theme_picker_screen.init(theme, theme_picker_done_cb, nullptr);
        app.orientation_screen.init(theme,
                                    orientation_layout_confirm_cb,
                                    nullptr,
                                    orientation_rotate_cb,
                                    nullptr);
        app.wireless_setup_screen.init(theme, wireless_deactivate_cb, nullptr);
        app.wifi_indicator.init(theme);
        sync_wifi_indicator();

        lv_obj_add_event_cb(app.info_screen.screen(),
                            info_screen_gesture_cb,
                            LV_EVENT_GESTURE,
                            nullptr);
        lv_obj_add_event_cb(app.info_screen.screen(),
                            info_screen_clicked_cb,
                            LV_EVENT_CLICKED,
                            nullptr);
        lv_obj_add_event_cb(app.settings_screen.screen(),
                            settings_screen_loaded_cb,
                            LV_EVENT_SCREEN_LOADED,
                            nullptr);

        // active_orientation() until reboot
        app.info_screen.rebuild(settings.num_panels,
                                to_gui_orientation(active_orientation()));
    }

    /**
     * Tears down every screen built by build_screens(), returning a transient
     * blank screen the caller must lv_obj_delete() once a real screen has been
     * loaded in its place. Switches to that blank screen before deleting
     * anything since LVGL doesn't clear a display's "active screen" pointer
     * just because that object gets deleted out from under it,
     */
    FLASHMEM lv_obj_t *destroy_screens()
    {
        Composition &app = composition();

        lv_obj_t *transition = lv_obj_create(nullptr);
        lv_screen_load(transition);

        lv_obj_delete(app.info_screen.screen());
        lv_obj_delete(app.configurator_screen.screen());
        lv_obj_delete(app.signal_picker_screen.screen());
        lv_obj_delete(app.warning_screen.screen());
        if constexpr (LOGGING_AVAILABLE)
        {
            lv_obj_delete(app.logging_screen.screen());
        }
        lv_obj_delete(app.settings_screen.screen());
        lv_obj_delete(app.theme_picker_screen.screen());
        lv_obj_delete(app.orientation_screen.screen());
        lv_obj_delete(app.wireless_setup_screen.screen());
        // Not built by build_screens(), built by firmware_update_task()
        app.firmware_update_screen.destroy();
        app.wifi_indicator.destroy();

        return transition;
    }

    /**
     * Runs via lv_async_call() rather than from theme_picker_done_cb().
     * theme_picker_done_cb() fires from inside the ThemePickerScreen, and
     * destroy_screens() deletes all items inside of that screen, causing
     * reentrancy issues.
     */
    FLASHMEM void rebuild_screens_for_theme_change(void *user_data)
    {
        (void)user_data;

        // Read from saved config in case change to runtime_theme() didn't save
        runtime_theme().palette.accent = lv_color_hex(
            composition().config_store.get().settings.accent_color);

        rebuild_pending() = false;

        lv_obj_t *transition = destroy_screens();
        build_screens();

        if (rebuild_target() == RebuildTarget::Dashboard)
        {
            lv_screen_load(composition().info_screen.screen());
            boot_passes()     = 0;
            backlight_state() = BacklightState::AwaitingBootPasses;
        }
        else if (rebuild_target() == RebuildTarget::Wireless)
        {
            Composition &app = composition();
            app.wireless_setup_screen.open(
                app.remote_binding.build_view_model(),
                app.settings_screen.screen());
            if (backlight_state() == BacklightState::Blanked)
            {
                backlight_state() = BacklightState::Settling;
            }
        }
        else
        {
            composition().settings_screen.open();
        }
        lv_obj_delete(transition);
    }
    // namespace

    FLASHMEM void setup()
    {
#ifdef ARDUINO
        Serial.begin(115200);
#endif

        Platform &platform = platform_get();

        /**
         * This is loaded before deplay/touch begin() so orientation must be
         * known from boot.
         */
        Composition    &app      = composition();
        core::Settings &settings = app.config_store.get().settings;
        app.config_store.load();

        active_orientation() = settings.orientation;

        /**
         * Auto brightness starts at the Day brightness level as a fallback, but
         * updates to the value specified by the dimmer if possible.
         */
        live_brightness_mode() = settings.brightness_mode;
        live_auto_pct()        = settings.auto_brightness_pct;
        backlight_pct()
            = settings.brightness_mode == core::BrightnessMode::Night
                  ? settings.night_brightness
                  : settings.day_brightness;
        auto_brightness().start(backlight_pct(), platform.clock.millis());

        DisplayOrientation orientation
            = to_display_orientation(to_gui_orientation(settings.orientation));

        platform.display.begin();
        bool flipped    = flipped_for(settings, settings.orientation);
        panel_flipped() = flipped;
        platform.display.set_orientation(orientation, flipped);
        platform.touch.begin();
        platform.touch.set_orientation(orientation, flipped);
        uint32_t can_rx_lo;
        uint32_t can_rx_hi;
        core::uds_ecu_rx_range(can_rx_lo, can_rx_hi);
        platform.can.begin(can_rx_lo, can_rx_hi, CAN_BAUD);
        platform.serial.begin(REMOTE_SERIAL_BAUD);
        if constexpr (LOGGING_AVAILABLE)
        {
            platform.storage.begin();
            app.logger.begin();
        }

        lv_init();
        lv_tick_set_cb(tick_cb);

        uint16_t width;
        uint16_t height;
        platform.display.get_resolution(width, height);

        lv_display_t *display = lv_display_create(width, height);
        lv_display_set_flush_cb(display, display_flush_cb);

        uint16_t *frame_buf_1;
        uint16_t *frame_buf_2;
        size_t    frame_buf_bytes;
        if (platform.display.get_frame_buffers(
                frame_buf_1, frame_buf_2, frame_buf_bytes))
        {
            lv_display_set_buffers(display,
                                   frame_buf_1,
                                   frame_buf_2,
                                   frame_buf_bytes,
                                   LV_DISPLAY_RENDER_MODE_DIRECT);
        }
        else
        {
            lv_display_set_buffers(display,
                                   s_draw_buf_1,
                                   s_draw_buf_2,
                                   sizeof(s_draw_buf_1),
                                   LV_DISPLAY_RENDER_MODE_PARTIAL);
        }

        lv_indev_t *indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, touch_read_cb);
        lv_timer_set_period(lv_indev_get_read_timer(indev), TOUCH_POLL_MS);

        /**
         * Fallback guard in case the given accent_color isn't one of the
         * ACCENT_PRESETS available (i.e. from an old config). Defaults to first
         * ACCENT_PRESET in list.
         */
        bool valid_accent = false;
        for (uint8_t i = 0; i < gui::ACCENT_PRESET_COUNT; i++)
        {
            if (settings.accent_color == gui::ACCENT_PRESETS[i])
            {
                valid_accent = true;
                break;
            }
        }
        if (!valid_accent)
        {
            settings.accent_color = gui::ACCENT_PRESETS[0];
            app.config_store.save();
        }

        /**
         * Update runtime_theme()'s values from saved config before building
         * screens.
         */
        runtime_theme().palette.accent = lv_color_hex(settings.accent_color);
        runtime_theme().metrics = orientation == DisplayOrientation::Portrait
                                      ? gui::METRICS_PORTRAIT
                                      : gui::THEME_DEFAULT.metrics;

        app.remote_server.set_config_callback(remote_config_event_cb, nullptr);

        build_screens();

        sync_active_signals();
        app.scheduler.every(
            ACTIVE_SIGNAL_SYNC_MS, sync_active_signals_task, nullptr);

        app.scheduler.every(
            INFO_SCREEN_REFRESH_MS, refresh_info_screen_task, nullptr);
        app.scheduler.every(
            AUTO_BRIGHTNESS_PERIOD_MS, auto_brightness_task, nullptr);
        app.scheduler.every(remote::server::AP_IDLE_CHECK_PERIOD_MS,
                            remote_ap_idle_check_task,
                            nullptr);
        app.scheduler.every(
            WIRELESS_SCREEN_REFRESH_MS, refresh_wireless_screen_task, nullptr);
        if constexpr (LOGGING_AVAILABLE)
        {
            app.scheduler.every(
                LOG_SAMPLE_PERIOD_MS, logging_sample_task, nullptr);
            app.scheduler.every(LOGGING_SCREEN_REFRESH_MS,
                                refresh_logging_screen_task,
                                nullptr);
        }
        app.scheduler.every(
            FIRMWARE_UPDATE_REFRESH_MS, firmware_update_task, nullptr);
        app.scheduler.every(
            FIRMWARE_HEALTHY_AFTER_MS, firmware_health_task, nullptr);

        // Start watchdog to turn display backlight on.
        begin_backlight_wait();

        if (settings.open_orientation_on_boot)
        {
            /**
             * Cleared first, so a crash while booting can't make every later
             * boot end up here too.
             */
            settings.open_orientation_on_boot = false;
            app.config_store.save();

            app.orientation_screen.open(
                to_gui_orientation(active_orientation()),
                app.settings_screen.screen());

            // Static screen, turn backlight on when screen stops updating.
            lv_refr_now(nullptr);
            backlight_state() = BacklightState::Settling;
        }
        else
        {
            lv_screen_load(app.info_screen.screen());
        }

        show_failed_update_notice();

        platform_hang_watchdog(true);
    }

    void loop()
    {
        Composition &app = composition();

#ifdef ARDUINO
        poll_usb_serial();

        // Sniffer mode pauses the whole dashboard.
        if (s_sniff_state != SniffState::Off && sniff_tick())
        {
            lv_timer_handler();
            return;
        }
#endif

        app.scheduler.tick();

        // Drain before sending so tick() can send the next request immediately
        app.uds_client.poll(
            on_uds_response, nullptr, on_uds_negative_response, nullptr);
        app.uds_poller.tick();

        app.remote_link.poll(
            remote_evt_cb, nullptr, platform_get().clock.millis());

        lv_timer_handler();
    }

#if !defined(ARDUINO) && !defined(UNIT_TEST)
    int main()
    {
        setup();

        for (;;)
        {
            loop();
        }

        return 0;
    }
#endif
