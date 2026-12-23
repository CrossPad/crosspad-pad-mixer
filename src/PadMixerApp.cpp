/**
 * @file PadMixerApp.cpp
 * @brief Pad Mixer -- sixteen channel strips, one per pad, on one screen.
 *
 * DAW-style: a thin track, a flat rectangular cap, the value above and the
 * pad number below in the pad's own colour. 320 px across sixteen strips
 * leaves each one 19 px, which is why the track is 3 px and the cap 13 --
 * wide enough to grab, narrow enough to leave a gap between neighbours.
 *
 * Each fader is the current kit's per-pad volume, applied to the engine as it
 * moves, so it can be ridden against a running sequence. The pad under the
 * finger picks the channel; the sequence playing back never does, and neither
 * does a pad while the encoder is clicked into a fader -- that one stays in
 * hand while the pads are played against it.
 *
 * Beside each track, at the strip's right edge, a meter: the pad's peak as
 * the engine renders it, after the fader, -48..0 dBFS, falling ~60 dB/s,
 * yellow from -6 dB and red for half a second after a clip. The engine measures
 * only while the app is open (IPadMix::setMetering()).
 */

#include "crosspad-pad-mixer/PadMixerApp.hpp"
#include "crosspad-gui/design/cp_scale.h"
#include "crosspad-gui/components/nav_group.h"
#include "crosspad-pad-mixer/PadMixerPadLogic.hpp"

// `class App` lives in a different header per platform, but both derive from
// crosspad_gui::AppBase<App>, so the lifecycle calls used here are identical.
#if __has_include("pc_stubs/PcApp.hpp")
  #include "pc_stubs/PcApp.hpp"
#else
  #include "crosspad-gui/app/App.hpp"
#endif

#include "crosspad/app/AppRegistrar.hpp"
#include "crosspad/kit/IKitManager.hpp"
#include "crosspad/kit/KitInfo.hpp"
#include "crosspad/pad/IPadMix.hpp"
#include "crosspad/pad/PadManager.hpp"
#include "crosspad/platform/PlatformServices.hpp"
#include "crosspad-gui/components/power_gesture.h"
#include "crosspad-gui/twin/app_feed.h"
#include "crosspad-gui/twin/place.h"
#include "crosspad-gui/widgets/gui_helpers.h"

#include "lvgl.h"

#include <cmath>
#include <memory>
#include <string>

// Encoder navigation is an embedded-only concern -- the simulator drives the UI
// with a pointer. Snapshot whichever group was active before the app opened and
// restore that, rather than a global launcher group that goes stale whenever the
// launcher is rebuilt.
namespace app_feed = crosspad_gui::app_feed;

namespace {

constexpr int kChannels = 16;
constexpr uint32_t kTickMs = 50;
/// Meter scale: the bar runs kMeterSteps over kMeterFloorDb..0 dBFS.
constexpr float kMeterFloorDb = -48.0f;
constexpr int32_t kMeterSteps = 96;
/// ~60 dB/s at 50 ms a tick: 3 dB, six steps -- full scale to nothing in
/// under a second, so a hit reads as a hit.
constexpr int32_t kMeterFall = 6;
/// From -6 dB the bar turns yellow.
constexpr int32_t kMeterHot = kMeterSteps - 12;
/// A clip keeps the bar red for this many ticks (0.5 s).
constexpr uint8_t kClipHoldTicks = 10;

const lv_color_t kBg        = lv_color_hex(0x121212);
const lv_color_t kStrip     = lv_color_hex(0x1c1c1c);
const lv_color_t kStripSel  = lv_color_hex(0x2a2a2a);
const lv_color_t kTrack     = lv_color_hex(0x3a3a3a);
const lv_color_t kFill      = lv_color_hex(0x2f8fd8);
const lv_color_t kCap       = lv_color_hex(0xd8d8d8);
const lv_color_t kText      = lv_color_hex(0xb0b0b0);
const lv_color_t kAccent    = lv_color_hex(0x3fa9f5);
const lv_color_t kMeterOk   = lv_color_hex(0x3ec96b);
const lv_color_t kMeterHotC = lv_color_hex(0xe8c33a);
const lv_color_t kMeterClip = lv_color_hex(0xe84a3a);

struct Channel {
    lv_obj_t* strip  = nullptr;
    lv_obj_t* value  = nullptr;
    lv_obj_t* fader  = nullptr;
    lv_obj_t* number = nullptr;
    lv_obj_t* meter  = nullptr;
    int32_t level    = 0;   ///< what the meter shows, in steps
    uint8_t clip     = 0;   ///< ticks the clip colour has left
    lv_color_t color = {};  ///< the indicator's colour now, so it is set on change only
};

Channel s_ch[kChannels];
lv_obj_t* s_root = nullptr;
lv_obj_t* s_title = nullptr;
/// The kit the faders show, by path: a kit swapped while the app is open
/// must not leave sixteen faders moving the old kit's numbers.
std::string s_kitPath;
lv_timer_t* s_timer = nullptr;
int s_selected = -1;

std::shared_ptr<PadMixerPadLogic> s_padLogic;

lv_group_t* s_encGroup = nullptr;

crosspad::KitInfo* current_kit()
{
    auto* km = crosspad::getKitManager();
    return km ? km->getCurrentKit() : nullptr;
}

/// The two engines count volume differently: 0..127 for a sample kit,
/// 0..100 for a pitched one.
int32_t volume_max(const crosspad::KitInfo* kit)
{
    return (kit && kit->engine == crosspad::KitEngine::Pitched) ? 100 : 127;
}

void select_channel(int idx)
{
    if (idx == s_selected) return;
    if (s_selected >= 0) lv_obj_set_style_bg_color(s_ch[s_selected].strip, kStrip, 0);
    s_selected = idx;
    if (idx >= 0) lv_obj_set_style_bg_color(s_ch[idx].strip, kStripSel, 0);
}

/// Into the kit and straight to whichever engine plays it. Marked modified
/// the way the pad editors mark it, so the Sampler's save prompt offers it.
void apply_volume(int idx, int32_t vol)
{
    crosspad::KitInfo* kit = current_kit();
    if (!kit) return;
    crosspad::Pad& pad = kit->pads[idx];
    pad.volume = vol;
    pad.dirtyModified = true;
    if (auto* mix = crosspad::getPlatformServices().padMix) {
        mix->setPadMix((uint8_t)idx, pad.volume, pad.pan);
    }
}

void fader_changed_cb(lv_event_t* e)
{
    const int idx = (int)(intptr_t)lv_event_get_user_data(e);
    lv_obj_t* fader = static_cast<lv_obj_t*>(lv_event_get_target(e));
    const int32_t vol = lv_slider_get_value(fader);
    lv_label_set_text_fmt(s_ch[idx].value, "%d", (int)vol);
    apply_volume(idx, vol);
}

void fader_focused_cb(lv_event_t* e)
{
    // The default group refocuses a neighbour while the screen is being
    // deleted, after PadMixer_destroy() has let the channels go.
    if (!s_root) return;
    select_channel((int)(intptr_t)lv_event_get_user_data(e));
}

/// Faders, labels and title from the current kit's pads.
void sync_from_kit()
{
    crosspad::KitInfo* kit = current_kit();
    s_kitPath = kit ? kit->path : std::string();
    if (s_title) lv_label_set_text(s_title, kit ? kit->name.c_str() : "No kit");
    const int32_t max = volume_max(kit);
    for (int i = 0; i < kChannels; ++i) {
        Channel& ch = s_ch[i];
        if (!ch.fader) continue;
        const crosspad::Pad* pad = kit ? &kit->pads[i] : nullptr;
        int32_t vol = pad ? pad->volume : max;
        if (vol < 0) vol = 0;
        if (vol > max) vol = max;
        lv_slider_set_range(ch.fader, 0, max);
        lv_slider_set_value(ch.fader, vol, LV_ANIM_OFF);
        lv_label_set_text_fmt(ch.value, "%d", (int)vol);
        lv_obj_set_style_text_color(ch.number, pad ? lv_color_hex(pad->color) : kText, 0);
    }
}

/// Linear peak (1.0 = full scale) to meter steps.
int32_t meter_steps(float peak)
{
    if (peak <= 0.0f) return 0;
    const float db = 20.0f * std::log10(peak);
    if (db <= kMeterFloorDb) return 0;
    if (db >= 0.0f) return kMeterSteps;
    return (int32_t)((db - kMeterFloorDb) * (float)kMeterSteps / -kMeterFloorDb);
}

/* A computer that shows this CrossPad plays nothing: the meters are sent to it
 * (crosspad-gui twin/app_feed.h). A byte whether the engine has any, then a
 * u16 a pad, 4096 full scale. */
constexpr float kFeedFull = 4096.0f;
constexpr uint32_t kFeedAgainMs = 2000;      // at rest: the app there may have opened after the last one

void show_elsewhere(const float (&peaks)[kChannels], bool have)
{
    static uint32_t told = 0, at = 0;
    static bool moving = false;
    if (!app_feed::wanted()) return;
    uint8_t m[1 + kChannels * 2] = {(uint8_t)(have ? 1 : 0)};
    bool any = false;
    for (int i = 0; i < kChannels; ++i) {
        const float v = peaks[i] * kFeedFull;
        const uint16_t p = v >= 65535.0f ? 65535 : v > 0.0f ? (uint16_t)v : 0;
        m[1 + i * 2] = (uint8_t)p;
        m[2 + i * 2] = (uint8_t)(p >> 8);
        any = any || p;
    }
    if (!any && !moving && told == app_feed::session() && lv_tick_elaps(at) < kFeedAgainMs) return;
    if (!app_feed::send("PadMixer", m, sizeof(m))) return;
    told = app_feed::session();
    at = lv_tick_get();
    moving = any;
}

#ifndef ESP_PLATFORM
float s_fed[kChannels] = {};
bool  s_fedHave = true;

void take_meters(const uint8_t* d, size_t n, uint32_t)
{
    if (n != 1 + kChannels * 2) return;
    s_fedHave = d[0] != 0;
    for (int i = 0; i < kChannels; ++i) {
        const float p = (float)(d[1 + i * 2] | (d[2 + i * 2] << 8)) / kFeedFull;
        if (p > s_fed[i]) s_fed[i] = p;
    }
}
#endif

/// Where the app is, for a computer that shows it (crosspad-gui twin/place.h).
void place(crosspad_gui::Place& p)
{
    int pad = s_selected;
    p.num(pad, -1, kChannels - 1);
    if (p.arrived()) select_channel(pad);
}

/// Each pad's peak since the last tick into its meter. A platform whose
/// engine has no meters hides them.
void update_meters()
{
    auto* mix = crosspad::getPlatformServices().padMix;
    float peaks[kChannels] = {};
    bool have = mix && mix->takePeaks(peaks);
    show_elsewhere(peaks, have);
#ifndef ESP_PLATFORM
    if (app_feed::following()) {
        have = s_fedHave;
        for (int i = 0; i < kChannels; ++i) { peaks[i] = s_fed[i]; s_fed[i] = 0.0f; }
    }
#endif
    for (int i = 0; i < kChannels; ++i) {
        Channel& ch = s_ch[i];
        if (!ch.meter) continue;
        if (!have) {
            lv_obj_add_flag(ch.meter, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(ch.meter, LV_OBJ_FLAG_HIDDEN);
        const int32_t hit = meter_steps(peaks[i]);
        const int32_t fallen = ch.level > kMeterFall ? ch.level - kMeterFall : 0;
        const int32_t level = hit > fallen ? hit : fallen;
        if (peaks[i] >= 1.0f) ch.clip = kClipHoldTicks;
        else if (ch.clip) --ch.clip;
        const lv_color_t c = ch.clip ? kMeterClip : (level >= kMeterHot ? kMeterHotC : kMeterOk);
        if (!lv_color_eq(c, ch.color)) {
            ch.color = c;
            lv_obj_set_style_bg_color(ch.meter, c, LV_PART_INDICATOR);
        }
        if (level != ch.level) {
            ch.level = level;
            lv_bar_set_value(ch.meter, level, LV_ANIM_OFF);
        }
    }
}

/// Whether a level was set elsewhere: over MIDI, or in the kit of a CrossPad shown here.
bool levels_moved(const crosspad::KitInfo& kit)
{
    const int32_t max = volume_max(&kit);
    for (int i = 0; i < kChannels; ++i) {
        const int32_t vol = kit.pads[i].volume;
        if (lv_slider_get_value(s_ch[i].fader) != (vol < 0 ? 0 : vol > max ? max : vol)) return true;
    }
    return false;
}

void tick_cb(lv_timer_t*)
{
    crosspad::KitInfo* kit = current_kit();
    if ((kit ? kit->path : std::string()) != s_kitPath || (kit && levels_moved(*kit))) sync_from_kit();
    update_meters();
    if (!s_padLogic) return;
    const int hit = s_padLogic->takeHitPad();
    if (hit < 0 || hit >= kChannels) return;
    // A fader being turned keeps the focus: the hit is dropped, not queued.
    if (s_encGroup && lv_group_get_editing(s_encGroup)) return;
    // Through the group, so the encoder then turns the fader that was hit.
    if (s_encGroup) { lv_group_focus_obj(s_ch[hit].fader); return; }
    select_channel(hit);
}

// Back on the screen is the power click's back: to the app this one was opened
// from -- Arrange's track menu, its song playing on -- or home.
void back_cb(lv_event_t*)
{
    crosspad_gui::powerBack();
}

lv_obj_t* make_fader(lv_obj_t* parent, int idx, int32_t max, int32_t value)
{
    lv_obj_t* f = lv_slider_create(parent);
    lv_obj_set_width(f, CP_S(3));
    lv_obj_set_flex_grow(f, 1);
    lv_slider_set_range(f, 0, max);
    lv_slider_set_value(f, value, LV_ANIM_OFF);

    lv_obj_set_style_bg_color(f, kTrack, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(f, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(f, CP_S(1), LV_PART_MAIN);
    lv_obj_set_style_pad_all(f, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(f, kFill, LV_PART_INDICATOR);
    lv_obj_set_style_radius(f, CP_S(1), LV_PART_INDICATOR);

    // The cap: the knob grows from the 3 px track by its padding, 5 a side
    // and 3 top and bottom -> 13 x 9, flat like a console fader's.
    lv_obj_set_style_bg_color(f, kCap, LV_PART_KNOB);
    lv_obj_set_style_radius(f, CP_S(1), LV_PART_KNOB);
    lv_obj_set_style_pad_left(f, CP_S(5), LV_PART_KNOB);
    lv_obj_set_style_pad_right(f, CP_S(5), LV_PART_KNOB);
    lv_obj_set_style_pad_top(f, CP_S(3), LV_PART_KNOB);
    lv_obj_set_style_pad_bottom(f, CP_S(3), LV_PART_KNOB);
    lv_obj_set_style_shadow_width(f, 0, LV_PART_KNOB);
    lv_obj_set_style_bg_color(f, kAccent, (lv_style_selector_t)LV_PART_KNOB | LV_STATE_FOCUSED);
    lv_obj_set_style_bg_color(f, kAccent, (lv_style_selector_t)LV_PART_KNOB | LV_STATE_EDITED);

    // A 3 px target is not something a finger finds; widen the touch area to
    // the strip.
    lv_obj_set_ext_click_area(f, CP_S(8));

    lv_obj_add_event_cb(f, fader_changed_cb, LV_EVENT_VALUE_CHANGED, (void*)(intptr_t)idx);
    lv_obj_add_event_cb(f, fader_focused_cb, LV_EVENT_FOCUSED, (void*)(intptr_t)idx);
    return f;
}

/// A thin bar at the lane's right edge, clear of the fader's cap (13 px
/// wide, centred) and outside the layout, so the fader keeps the lane.
lv_obj_t* make_meter(lv_obj_t* lane)
{
    lv_obj_t* m = lv_bar_create(lane);
    lv_obj_add_flag(m, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_remove_flag(m, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(m, CP_S(2), LV_PCT(100));
    lv_obj_align(m, LV_ALIGN_RIGHT_MID, CP_S(-1), 0);
    lv_bar_set_range(m, 0, kMeterSteps);
    lv_bar_set_value(m, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(m, kTrack, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(m, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(m, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(m, 0, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(m, kMeterOk, LV_PART_INDICATOR);
    return m;
}

} // namespace

lv_obj_t* PadMixer_create(lv_obj_t* parent, App* app)
{
    s_encGroup = crosspad_gui::nav_group_open();

    s_root = lv_obj_create(parent);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_root, kBg, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_radius(s_root, 0, 0);
    lv_obj_set_style_pad_all(s_root, CP_S(2), 0);
    lv_obj_set_style_pad_row(s_root, CP_S(2), 0);
    lv_obj_set_flex_flow(s_root, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    crosspad::KitInfo* kit = current_kit();
    const int32_t max = volume_max(kit);

    // -- title bar: the way out, and whose pads these are --
    lv_obj_t* bar = lv_obj_create(s_root);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, LV_PCT(100), CP_S(22));
    lv_obj_set_style_pad_column(bar, CP_S(6), 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* backBtn = lv_button_create(bar);
    lv_obj_set_size(backBtn, CP_S(48), CP_S(20));
    lv_obj_set_style_pad_all(backBtn, 0, 0);
    lv_obj_add_event_cb(backBtn, back_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* backLabel = lv_label_create(backBtn);
    lv_label_set_text(backLabel, LV_SYMBOL_LEFT " Back");
    lv_obj_set_style_text_font(backLabel, &lv_font_montserrat_10, 0);
    lv_obj_center(backLabel);

    s_title = lv_label_create(bar);
    lv_obj_set_style_text_color(s_title, kText, 0);
    lv_obj_set_flex_grow(s_title, 1);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_DOT);

    if (s_encGroup) lv_group_add_obj(s_encGroup, backBtn);

    // -- the console: sixteen strips sharing the width evenly --
    lv_obj_t* console = lv_obj_create(s_root);
    lv_obj_remove_style_all(console);
    lv_obj_set_width(console, LV_PCT(100));
    lv_obj_set_flex_grow(console, 1);
    lv_obj_set_style_pad_column(console, CP_S(1), 0);
    lv_obj_set_flex_flow(console, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(console, LV_OBJ_FLAG_SCROLLABLE);
    /* Shared out here and not by LVGL's flex grow, whose versions round the
     * rest differently: a computer showing this screen has another one. */
    lv_obj_update_layout(console);
    const int32_t span = lv_obj_get_content_width(console) + CP_S(1);

    for (int i = 0; i < kChannels; ++i) {
        Channel& ch = s_ch[i];
        const crosspad::Pad* pad = kit ? &kit->pads[i] : nullptr;

        ch.strip = lv_obj_create(console);
        lv_obj_remove_style_all(ch.strip);
        lv_obj_set_height(ch.strip, LV_PCT(100));
        lv_obj_set_width(ch.strip, (i + 1) * span / kChannels - i * span / kChannels - CP_S(1));
        lv_obj_set_style_bg_color(ch.strip, kStrip, 0);
        lv_obj_set_style_bg_opa(ch.strip, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(ch.strip, CP_S(2), 0);
        lv_obj_set_style_pad_ver(ch.strip, CP_S(3), 0);
        lv_obj_set_style_pad_row(ch.strip, CP_S(3), 0);
        lv_obj_set_flex_flow(ch.strip, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(ch.strip, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_flag(ch.strip, LV_OBJ_FLAG_SCROLLABLE);

        int32_t vol = pad ? pad->volume : max;
        if (vol < 0) vol = 0;
        if (vol > max) vol = max;

        ch.value = lv_label_create(ch.strip);
        lv_obj_set_style_text_font(ch.value, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(ch.value, kText, 0);
        lv_label_set_text_fmt(ch.value, "%d", (int)vol);

        // Room above and below the track for the cap's overhang.
        lv_obj_t* lane = lv_obj_create(ch.strip);
        lv_obj_remove_style_all(lane);
        lv_obj_set_width(lane, LV_PCT(100));
        lv_obj_set_flex_grow(lane, 1);
        lv_obj_set_style_pad_ver(lane, CP_S(5), 0);
        lv_obj_set_flex_flow(lane, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(lane, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_flag(lane, LV_OBJ_FLAG_SCROLLABLE);
        ch.fader = make_fader(lane, i, max, vol);
        ch.meter = make_meter(lane);
        ch.color = kMeterOk;

        ch.number = lv_label_create(ch.strip);
        lv_obj_set_style_text_font(ch.number, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(ch.number,
                                    pad ? lv_color_hex(pad->color) : kText, 0);
        lv_label_set_text_fmt(ch.number, "%d", i + 1);

        if (s_encGroup) lv_group_add_obj(s_encGroup, ch.fader);
    }

    // -- pad logic --
    // Registration only. Activation is framework-owned: AppBase::start() pushes
    // the pad logic named in REGISTER_APP_PL and destroyApp() pops it, so this
    // app must never call setActivePadLogic() itself.
    if (!s_padLogic) {
        s_padLogic = std::make_shared<PadMixerPadLogic>();
        crosspad::getPadManager().registerPadLogic("PadMixer", s_padLogic);
    }

    if (s_encGroup) lv_group_focus_obj(backBtn);

    sync_from_kit();
    if (auto* mix = crosspad::getPlatformServices().padMix) mix->setMetering(true);
    s_timer = lv_timer_create(tick_cb, kTickMs, nullptr);
#ifndef ESP_PLATFORM
    if (app_feed::following()) app_feed::setReceiver(take_meters);
#endif
    crosspad_gui::Place::set(place);

    if (app) {
        app->setOnShow([](lv_obj_t*) {
            if (s_timer) lv_timer_resume(s_timer);
        });
        app->setOnHide([](lv_obj_t*) {
            if (s_timer) lv_timer_pause(s_timer);
        });
    }

    return s_root;
}

void PadMixer_destroy(lv_obj_t* root)
{
    crosspad_gui::Place::clear(place);
#ifndef ESP_PLATFORM
    if (app_feed::following()) app_feed::setReceiver(nullptr);
#endif
    if (s_timer) {
        lv_timer_delete(s_timer);
        s_timer = nullptr;
    }
    if (auto* mix = crosspad::getPlatformServices().padMix) mix->setMetering(false);
    for (auto& ch : s_ch) ch = Channel{};
    s_selected = -1;
    s_root = nullptr;
    s_title = nullptr;
    s_kitPath.clear();

    crosspad_gui::nav_group_close(s_encGroup);

    if (root) lv_obj_delete_async(root);
}

// Auto-registration: the app shows up in the launcher with no wiring anywhere
// else. The last argument names the pad logic registered above.
REGISTER_APP_PL(PadMixer, nullptr, "pad-mixer.png",
                PadMixer_create, PadMixer_destroy,
                nullptr, nullptr, nullptr, 0, "PadMixer")
