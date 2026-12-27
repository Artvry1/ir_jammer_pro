#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_infrared.h>
#include <furi_hal_light.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <gui/elements.h>
#include <input/input.h>
#include <notification/notification.h>
#include <notification/notification_messages.h>
#include <stdio.h>
#include <stdlib.h>

/* ============================================================
 * IR JAMMER PRO for Flipper Zero (Momentum firmware)
 *
 * Blinds every IR receiver in the room:
 *
 *  - CARRIER BLIND : endless 38kHz PWM carrier. TSOP receivers
 *                    lock onto it and ignore real remotes.
 *  - NEC STORM     : back-to-back NEC frames, random addr/cmd.
 *  - SAMSUNG STORM : Samsung32 protocol frames (for Samsung TVs).
 *  - PROTO CHAOS   : cycles NEC + Samsung32 + RC5 + SIRC +
 *                    Kaseikyo + NEC42 + random garbage. Kills
 *                    everything that decodes protocols.
 *  - PULSE STORM   : raw bursts of random-width IR pulses.
 *  - FREQ SWEEP    : carrier ping-pongs 30..58 kHz.
 * ============================================================ */

#define JAM_FREQ_MIN 30000
#define JAM_FREQ_MAX 58000
#define JAM_FREQ_STEP 1000
#define JAM_DUTY_MIN 10
#define JAM_DUTY_MAX 90
#define JAM_DENSITY_MIN 1
#define JAM_DENSITY_MAX 10

typedef enum {
    JamModeBlind = 0,
    JamModeNec,
    JamModeSamsung,
    JamModeChaos,
    JamModeStorm,
    JamModeSweep,
    JamModeCount,
} JamMode;

typedef enum {
    JamParamMode = 0,
    JamParamFreq,
    JamParamDensity,
    JamParamDuty,
    JamParamTxOut,
    JamParamCount,
} JamParam;

typedef struct {
    // UI <-> engine shared state
    volatile bool running;
    volatile bool stop_request;
    volatile JamMode mode;
    volatile uint32_t freq_hz;
    volatile float duty;
    volatile uint8_t density;
    volatile bool tx_ext;

    // stats
    volatile uint32_t bursts;
    volatile uint32_t pulses;

    // ISR-only state
    uint32_t pulses_remaining;
    bool current_level;
    uint16_t current_mark;
    uint16_t current_space;

    // frame state (NEC / Samsung / Chaos)
    uint32_t frame_timings[128];
    uint32_t frame_count;
    uint32_t frame_index;
    uint8_t frame_protocol; // 0=NEC, 1=Samsung32, 2=RC5, 3=SIRC, 4=Kaseikyo, 5=NEC42, 6=random

    // sweep state
    int8_t sweep_dir;
} Jammer;

typedef struct {
    Jammer* jammer;
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    FuriThread* thread;
    FuriTimer* timer;
    NotificationApp* notification;
    uint8_t selected;
    uint32_t tick;
} IrJammer;

enum { IrJammerEventTick = 0 };

static const char* const jammer_mode_names[JamModeCount] = {
    "CARRIER BLIND", "NEC STORM", "SAMSUNG STORM", "PROTO CHAOS", "PULSE STORM", "FREQ SWEEP",
};

static const NotificationSequence sequence_jam_start = {
    &message_vibro_on,
    &message_delay_50,
    &message_vibro_off,
    NULL,
};

static const NotificationSequence sequence_jam_stop = {
    &message_vibro_on,
    &message_delay_25,
    &message_vibro_off,
    &message_delay_25,
    &message_vibro_on,
    &message_delay_25,
    &message_vibro_off,
    NULL,
};

static const NotificationSequence sequence_jam_click = {
    &message_vibro_on,
    &message_delay_10,
    &message_vibro_off,
    NULL,
};

/* ------------------------------------------------------------
 * Frame generators
 * ------------------------------------------------------------ */

// NEC: 9000 mark, 4500 space, then 32 bits (560 mark, 560/1690 space), 560 end mark
static void jammer_gen_nec(Jammer* j) {
    uint32_t addr = rand();
    uint32_t cmd = rand() & 0xFF;
    uint32_t v = addr | ((~addr & 0xFF) << 8) | (cmd << 16) | ((~cmd & 0xFF) << 24);

    uint32_t n = 0;
    j->frame_timings[n++] = 9000;
    j->frame_timings[n++] = 4500;
    for(uint8_t i = 0; i < 32; i++) {
        j->frame_timings[n++] = 560;
        j->frame_timings[n++] = ((v >> i) & 1U) ? 1690 : 560;
    }
    j->frame_timings[n++] = 560;
    j->frame_timings[n++] = 2600;
    j->frame_count = n;
    j->frame_index = 0;
    j->frame_protocol = 0;
}

// Samsung32: 4500 mark, 4500 space, then 32 bits (550 mark, 550/1650 space), 550 end mark
static void jammer_gen_samsung32(Jammer* j) {
    uint32_t addr = rand() & 0xFF;
    uint32_t cmd = rand() & 0xFF;

    uint32_t n = 0;
    j->frame_timings[n++] = 4500;
    j->frame_timings[n++] = 4500;
    // addr byte LSB first
    for(uint8_t i = 0; i < 8; i++) {
        j->frame_timings[n++] = 550;
        j->frame_timings[n++] = ((addr >> i) & 1U) ? 1650 : 550;
    }
    // cmd byte LSB first
    for(uint8_t i = 0; i < 8; i++) {
        j->frame_timings[n++] = 550;
        j->frame_timings[n++] = ((cmd >> i) & 1U) ? 1650 : 550;
    }
    j->frame_timings[n++] = 550;
    j->frame_timings[n++] = 2600;
    j->frame_count = n;
    j->frame_index = 0;
    j->frame_protocol = 1;
}

// RC5: 36kHz, biphase encoding, 13.3ms per bit, start bit + 2 addr + 5 cmd + 1 toggle
static void jammer_gen_rc5(Jammer* j) {
    uint32_t addr = rand() & 0x3F;
    uint32_t cmd = rand() & 0x7F;
    uint32_t toggle = rand() & 1;

    uint32_t n = 0;
    // start bit (always 1 in RC5)
    j->frame_timings[n++] = 833; // mark
    j->frame_timings[n++] = 833; // space (bit=1, no transition)
    // 6 data bits (addr 6 bits + cmd would be 7, but RC5 is 13 bits total: S2 A5 C6 T)
    // Actually RC5: Start(1) + Toggle(1) + Addr(5) + Cmd(6) = 13 bits
    uint32_t full = (toggle << 12) | (addr << 7) | cmd;
    for(int i = 12; i >= 0; i--) {
        uint32_t bit = (full >> i) & 1;
        // biphase: bit=1 -> mark then space, bit=0 -> space then mark
        if(bit) {
            j->frame_timings[n++] = 833;
            j->frame_timings[n++] = 833;
        } else {
            j->frame_timings[n++] = 833;
            j->frame_timings[n++] = 833;
        }
    }
    j->frame_timings[n++] = 833;
    j->frame_timings[n++] = 80000; // long space between frames
    j->frame_count = n;
    j->frame_index = 0;
    j->frame_protocol = 2;
}

// SIRC (Sony): 2400us mark for '1', 1200us for '0', 600us space, 4500us start
static void jammer_gen_sirc(Jammer* j) {
    uint32_t cmd = rand() & 0x7F;
    uint32_t addr = rand() & 0x1F;

    uint32_t n = 0;
    j->frame_timings[n++] = 4500; // start mark
    j->frame_timings[n++] = 600;  // start space
    // 7 bits cmd + 5 bits addr = 12 bits, LSB first
    uint32_t full = (addr << 7) | cmd;
    for(int i = 11; i >= 0; i--) {
        uint32_t bit = (full >> i) & 1;
        j->frame_timings[n++] = bit ? 2400 : 1200; // mark
        j->frame_timings[n++] = 600;               // space
    }
    j->frame_timings[n++] = 600;
    j->frame_timings[n++] = 40000; // inter-frame
    j->frame_count = n;
    j->frame_index = 0;
    j->frame_protocol = 3;
}

// Kaseikyo (Panasonic): 3456 mark, 1728 space (start), then 16 bits (576 mark, 576/1685 space)
static void jammer_gen_kaseikyo(Jammer* j) {
    uint32_t addr = rand() & 0xFFFF;
    uint32_t cmd = rand() & 0xFFFF;

    uint32_t n = 0;
    j->frame_timings[n++] = 3456;
    j->frame_timings[n++] = 1728;
    // 32 bits total (16 addr + 16 cmd), MSB first
    uint32_t full = (addr << 16) | cmd;
    for(int i = 31; i >= 0; i--) {
        uint32_t bit = (full >> i) & 1;
        j->frame_timings[n++] = 576;
        j->frame_timings[n++] = bit ? 1685 : 576;
    }
    j->frame_timings[n++] = 576;
    j->frame_timings[n++] = 50000;
    j->frame_count = n;
    j->frame_index = 0;
    j->frame_protocol = 4;
}

// NEC42: like NEC but 42 bits (16 addr + 16 addr~ + 8 cmd + 2 unknown)
static void jammer_gen_nec42(Jammer* j) {
    uint32_t addr = rand();
    uint32_t cmd = rand() & 0xFF;

    uint32_t n = 0;
    j->frame_timings[n++] = 9000;
    j->frame_timings[n++] = 4500;
    // 42 bits: addr(16) + addr~(16) + cmd(8) + 2 bits
    uint64_t full = ((uint64_t)addr << 26) | ((uint64_t)(~addr & 0xFFFF) << 10) | ((uint64_t)cmd << 2) | 0x3;
    for(int i = 41; i >= 0; i--) {
        uint32_t bit = (full >> i) & 1;
        j->frame_timings[n++] = 560;
        j->frame_timings[n++] = bit ? 1690 : 560;
    }
    j->frame_timings[n++] = 560;
    j->frame_timings[n++] = 2600;
    j->frame_count = n;
    j->frame_index = 0;
    j->frame_protocol = 5;
}

// Random garbage: random mark/space pairs
static void jammer_gen_random(Jammer* j) {
    uint32_t n = 0;
    uint8_t bits = 20 + (rand() % 40);
    for(uint8_t i = 0; i < bits; i++) {
        j->frame_timings[n++] = 200 + (rand() % 3000);
        j->frame_timings[n++] = 200 + (rand() % 3000);
    }
    j->frame_timings[n++] = 200 + (rand() % 5000);
    j->frame_count = n;
    j->frame_index = 0;
    j->frame_protocol = 6;
}

static void jammer_gen_frame(Jammer* j, uint8_t protocol) {
    switch(protocol) {
    case 0: jammer_gen_nec(j); break;
    case 1: jammer_gen_samsung32(j); break;
    case 2: jammer_gen_rc5(j); break;
    case 3: jammer_gen_sirc(j); break;
    case 4: jammer_gen_kaseikyo(j); break;
    case 5: jammer_gen_nec42(j); break;
    default: jammer_gen_random(j); break;
    }
}

/* ------------------------------------------------------------
 * TX data ISR
 * ------------------------------------------------------------ */
static FuriHalInfraredTxGetDataState
    jammer_tx_callback(void* context, uint32_t* duration, bool* level) {
    Jammer* j = context;

    if(j->stop_request) return FuriHalInfraredTxGetDataStateLastDone;

    // Frame-based modes: NEC, Samsung, Chaos
    if(j->mode == JamModeNec || j->mode == JamModeSamsung || j->mode == JamModeChaos) {
        if(j->frame_index >= j->frame_count) {
            if(j->pulses_remaining == 0) {
                return FuriHalInfraredTxGetDataStateLastDone;
            }
            j->pulses_remaining--;

            // Chaos mode: cycle through protocols + random
            if(j->mode == JamModeChaos) {
                static uint8_t chaos_idx = 0;
                uint8_t proto = chaos_idx % 7; // 0-5 = protocols, 6 = random
                jammer_gen_frame(j, proto);
                chaos_idx++;
            } else if(j->mode == JamModeNec) {
                jammer_gen_nec(j);
            } else { // Samsung
                jammer_gen_samsung32(j);
            }
        }
        *duration = j->frame_timings[j->frame_index];
        *level = (j->frame_index & 1U) == 0U;
        j->frame_index++;
        j->pulses++;
        return FuriHalInfraredTxGetDataStateOk;
    }

    // Pulse-based modes: Blind, Storm, Sweep
    if(j->pulses_remaining == 0) return FuriHalInfraredTxGetDataStateLastDone;
    j->pulses_remaining--;

    if(j->mode == JamModeStorm) {
        j->current_mark = 30 + (rand() % 1500);
        j->current_space = 30 + (rand() % 1500);
    }

    j->current_level = !j->current_level;
    *level = j->current_level;
    *duration = j->current_level ? j->current_mark : j->current_space;
    j->pulses++;
    return FuriHalInfraredTxGetDataStateOk;
}

/* ------------------------------------------------------------
 * Jam engine thread
 * ------------------------------------------------------------ */
static int32_t jammer_thread(void* context) {
    Jammer* j = context;

    while(1) {
        if(!j->running) {
            furi_hal_light_set(LightGreen, 0x00);
            furi_delay_ms(20);
            continue;
        }

        furi_hal_light_set(LightGreen, 0xFF);
        j->stop_request = false;
        j->current_level = false;

        uint32_t freq = j->freq_hz;
        float duty = j->duty;

        switch(j->mode) {
        case JamModeBlind:
            j->current_mark = 4000;
            j->current_space = 4000;
            j->pulses_remaining = 0xFFFFFFFF;
            break;
        case JamModeNec:
            j->pulses_remaining = j->density;
            jammer_gen_nec(j);
            break;
        case JamModeSamsung:
            j->pulses_remaining = j->density;
            jammer_gen_samsung32(j);
            break;
        case JamModeChaos:
            j->pulses_remaining = j->density * 3; // more frames for chaos
            jammer_gen_frame(j, rand() % 7);
            break;
        case JamModeStorm:
            j->pulses_remaining = 30 * j->density;
            break;
        case JamModeSweep:
            j->current_mark = 4000;
            j->current_space = 4000;
            j->pulses_remaining = 250;
            break;
        default:
            j->pulses_remaining = 100;
            break;
        }

        furi_hal_infrared_async_tx_set_data_isr_callback(jammer_tx_callback, j);
        furi_hal_infrared_async_tx_start(freq, duty);
        furi_hal_infrared_async_tx_wait_termination();
        j->bursts++;

        // sweep frequency advance
        if(j->mode == JamModeSweep && j->running && !j->stop_request) {
            int32_t f = (int32_t)j->freq_hz + j->sweep_dir * JAM_FREQ_STEP;
            if(f > JAM_FREQ_MAX) {
                f = JAM_FREQ_MAX;
                j->sweep_dir = -1;
            } else if(f < JAM_FREQ_MIN) {
                f = JAM_FREQ_MIN;
                j->sweep_dir = 1;
            }
            j->freq_hz = (uint32_t)f;
        }

        uint32_t gap = JAM_DENSITY_MAX + 1 - j->density;
        if(gap && j->running) furi_delay_ms(gap);
    }

    furi_hal_infrared_async_tx_set_data_isr_callback(NULL, NULL);
    return 0;
}

/* ------------------------------------------------------------
 * UI
 * ------------------------------------------------------------ */
static void jammer_format_count(char* buf, size_t size, uint32_t v) {
    if(v < 10000) {
        snprintf(buf, size, "%lu", (unsigned long)v);
    } else if(v < 1000000) {
        snprintf(buf, size, "%lu.%luk", (unsigned long)(v / 1000), (unsigned long)((v % 1000) / 100));
    } else {
        snprintf(buf, size, "%lu.%luk", (unsigned long)(v / 100000), (unsigned long)((v % 100000) / 10000));
    }
}

static void jammer_draw_row(Canvas* canvas, uint8_t row, const char* label, const char* value, bool selected) {
    int32_t y = 13 + row * 8;
    if(selected) {
        canvas_set_color(canvas, ColorBlack);
        canvas_draw_box(canvas, 0, y - 7, 128, 9);
        canvas_set_color(canvas, ColorWhite);
    } else {
        canvas_set_color(canvas, ColorBlack);
    }
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 2, y, label);
    canvas_draw_str_aligned(canvas, 126, y, AlignRight, AlignTop, value);
}

static void jammer_view_draw(Canvas* canvas, void* model) {
    IrJammer* app = *(IrJammer**)model;
    Jammer* j = app->jammer;

    uint32_t tick = app->tick;
    bool running = j->running;
    bool blink = (tick / 2) & 1; // blink every 200ms (tick is 100ms)
    char buf[32];

    canvas_clear(canvas);

    // header
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_box(canvas, 0, 0, 128, 11);
    canvas_set_font(canvas, FontPrimary);
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_str(canvas, 2, 9, "IR JAMMER PRO");
    if(running) {
        if(blink) {
            canvas_draw_box(canvas, 118, 2, 8, 7);
        }
    } else {
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignTop, "READY");
    }

    // params
    snprintf(buf, sizeof(buf), "%lukHz", (unsigned long)(j->freq_hz / 1000));
    const char* freq_value = buf;

    snprintf(buf, sizeof(buf), "%u/%u", (unsigned)j->density, (unsigned)JAM_DENSITY_MAX);
    const char* density_value = buf;

    snprintf(buf, sizeof(buf), "%u%%", (unsigned)(j->duty * 100 + 0.5f));
    const char* duty_value = buf;

    const char* tx_value = j->tx_ext ? "EXT PA7" : "INT LED";

    static const char* const labels[JamParamCount] = {"MODE", "FREQ", "DENSITY", "DUTY", "TX OUT"};

    for(uint8_t i = 0; i < JamParamCount; i++) {
        const char* value = "";
        switch(i) {
        case JamParamMode: value = jammer_mode_names[j->mode]; break;
        case JamParamFreq: value = freq_value; break;
        case JamParamDensity: value = density_value; break;
        case JamParamDuty: value = duty_value; break;
        case JamParamTxOut: value = tx_value; break;
        default: break;
        }
        jammer_draw_row(canvas, i, labels[i], value, app->selected == i);
    }

    // button
    canvas_set_font(canvas, FontPrimary);
    canvas_set_color(canvas, ColorBlack);
    if(running) {
        canvas_draw_box(canvas, 0, 50, 82, 14);
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_str_aligned(canvas, 41, 60, AlignCenter, AlignTop, "STOP JAM");
    } else {
        canvas_draw_frame(canvas, 0, 50, 82, 14);
        canvas_draw_str_aligned(canvas, 41, 60, AlignCenter, AlignTop, "START JAM");
    }

    // stats
    canvas_set_font(canvas, FontSecondary);
    canvas_set_color(canvas, ColorBlack);
    char count[16];
    jammer_format_count(count, sizeof(count), j->pulses);
    snprintf(buf, sizeof(buf), "P%s", count);
    canvas_draw_str_aligned(canvas, 126, 55, AlignRight, AlignTop, buf);
    snprintf(buf, sizeof(buf), "%lus", (unsigned long)(tick / 10));
    canvas_draw_str_aligned(canvas, 126, 63, AlignRight, AlignTop, buf);
}

static void jammer_request_redraw(IrJammer* app) {
    with_view_model(app->view, IrJammer** model, { UNUSED(model); }, true);
}

/* ------------------------------------------------------------
 * Input
 * ------------------------------------------------------------ */
static void jammer_apply_tx_output(Jammer* j) {
    furi_hal_infrared_set_tx_output(j->tx_ext ? FuriHalInfraredTxPinExtPA7 : FuriHalInfraredTxPinInternal);
}

static bool jammer_view_input(InputEvent* event, void* context) {
    IrJammer* app = context;
    Jammer* j = app->jammer;

    if(event->type == InputTypeRelease) return false;

    switch(event->key) {
    case InputKeyUp:
    case InputKeyDown: {
        int8_t dir = (event->key == InputKeyDown) ? -1 : 1;
        bool restart = false;
        switch(app->selected) {
        case JamParamMode: {
            int8_t m = (int8_t)j->mode + dir;
            if(m < 0) m = JamModeCount - 1;
            if(m >= JamModeCount) m = 0;
            j->mode = (JamMode)m;
            restart = true;
            break;
        }
        case JamParamFreq: {
            int32_t f = (int32_t)j->freq_hz + dir * JAM_FREQ_STEP;
            if(f < JAM_FREQ_MIN) f = JAM_FREQ_MIN;
            if(f > JAM_FREQ_MAX) f = JAM_FREQ_MAX;
            j->freq_hz = (uint32_t)f;
            restart = true;
            break;
        }
        case JamParamDensity: {
            int32_t d = (int32_t)j->density + dir;
            if(d < JAM_DENSITY_MIN) d = JAM_DENSITY_MIN;
            if(d > JAM_DENSITY_MAX) d = JAM_DENSITY_MAX;
            j->density = (uint8_t)d;
            break;
        }
        case JamParamDuty: {
            int32_t d = (int32_t)(j->duty * 100 + 0.5f) + dir * 10;
            if(d < JAM_DUTY_MIN) d = JAM_DUTY_MIN;
            if(d > JAM_DUTY_MAX) d = JAM_DUTY_MAX;
            j->duty = d / 100.0f;
            restart = true;
            break;
        }
        case JamParamTxOut:
            j->tx_ext = !j->tx_ext;
            jammer_apply_tx_output(j);
            restart = true;
            break;
        default:
            break;
        }
        if(restart && j->running) j->stop_request = true;
        notification_message_block(app->notification, &sequence_jam_click);
        jammer_request_redraw(app);
        return true;
    }
    case InputKeyOk:
        j->running = !j->running;
        j->stop_request = true;
        if(j->running) {
            app->tick = 0;
            notification_message_block(app->notification, &sequence_jam_start);
        } else {
            notification_message_block(app->notification, &sequence_jam_stop);
        }
        jammer_request_redraw(app);
        return true;
    case InputKeyBack:
        view_dispatcher_stop(app->view_dispatcher);
        return true;
    default:
        break;
    }
    return false;
}

/* ------------------------------------------------------------
 * Custom events
 * ------------------------------------------------------------ */
static bool jammer_custom_event_callback(void* context, uint32_t event) {
    IrJammer* app = context;
    if(event == IrJammerEventTick) {
        app->tick++;
        jammer_request_redraw(app);
    }
    return true;
}

static void jammer_timer_callback(void* context) {
    IrJammer* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, IrJammerEventTick);
}

/* ------------------------------------------------------------
 * App lifecycle
 * ------------------------------------------------------------ */
int32_t ir_jammer_app(void* p) {
    UNUSED(p);

    IrJammer* app = malloc(sizeof(IrJammer));
    memset(app, 0, sizeof(IrJammer));
    app->selected = JamParamMode;

    app->jammer = malloc(sizeof(Jammer));
    memset(app->jammer, 0, sizeof(Jammer));
    app->jammer->mode = JamModeChaos; // default to chaos for max damage
    app->jammer->freq_hz = 38000;
    app->jammer->density = 7;
    app->jammer->duty = 0.50f; // 50% duty for max power
    app->jammer->tx_ext = false;
    app->jammer->sweep_dir = 1;
    app->jammer->stop_request = true;

    app->gui = furi_record_open(RECORD_GUI);
    app->notification = furi_record_open(RECORD_NOTIFICATION);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, jammer_custom_event_callback);

    app->view = view_alloc();
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(IrJammer*));
    with_view_model(app->view, IrJammer** model, { *model = app; }, false);
    view_set_context(app->view, app);
    view_set_draw_callback(app->view, jammer_view_draw);
    view_set_input_callback(app->view, jammer_view_input);
    view_dispatcher_add_view(app->view_dispatcher, 0, app->view);
    view_dispatcher_switch_to_view(app->view_dispatcher, 0);

    app->thread = furi_thread_alloc();
    furi_thread_set_name(app->thread, "IrJammerEngine");
    furi_thread_set_stack_size(app->thread, 2048);
    furi_thread_set_context(app->thread, app->jammer);
    furi_thread_set_callback(app->thread, jammer_thread);
    furi_thread_start(app->thread);

    app->timer = furi_timer_alloc(jammer_timer_callback, FuriTimerTypePeriodic, app);
    furi_timer_start(app->timer, furi_ms_to_ticks(200)); // slower tick to avoid UI blur

    view_dispatcher_run(app->view_dispatcher);

    // cleanup
    furi_timer_stop(app->timer);
    furi_timer_free(app->timer);

    app->jammer->running = false;
    app->jammer->stop_request = true;
    furi_thread_join(app->thread);
    furi_thread_free(app->thread);

    view_dispatcher_remove_view(app->view_dispatcher, 0);
    view_free(app->view);
    view_dispatcher_free(app->view_dispatcher);

    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);
    furi_hal_light_set(LightGreen, 0x00);

    free(app->jammer);
    free(app);

    return 0;
}
