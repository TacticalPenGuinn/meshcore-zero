#include <furi.h>
#include <furi_hal.h>
#include <expansion/expansion.h>
#include <gui/gui.h>
#include <gui/modules/text_input.h>
#include <gui/view_dispatcher.h>
#include <gui/view.h>

#define TAG "MeshcoreZero"

#define BAUD_RATE 115200
#define FRAME_MAX 176
#define NAME_MAX  20
#define TEXT_MAX  40
#define LINE_MAX  21

#define CMD_SEND_CHANNEL_TXT_MSG 3
#define CMD_SYNC_NEXT_MESSAGE    10
#define CMD_GET_CHANNEL          31
#define CMD_PEEK_RECENT          67

#define HIST_MAX 12
#define CHAN_MAX 8

#define PKT_OK            0x00
#define PKT_ERR           0x01
#define PKT_SELF_INFO     0x05
#define PKT_CONTACT_MSG   0x07
#define PKT_CHANNEL_MSG   0x08
#define PKT_NO_MORE       0x0A
#define PKT_CONTACT_MSG3  0x10
#define PKT_CHANNEL_MSG3  0x11
#define PKT_CHANNEL_INFO  0x12
#define PKT_MSG_WAITING   0x83

typedef enum {
    ViewChat,
    ViewKeyboard,
} AppView;

typedef enum {
    EvStop = (1 << 0),
    EvRx = (1 << 1),
    EvUi = (1 << 2),
} Ev;

typedef enum {
    StConnect,
    StChannel,
    StPeek,
    StSend,
    StIdle,
} LinkState;

typedef struct {
    char text[TEXT_MAX + 1];
    uint32_t ts;
} HistItem;

typedef struct {
    char name[16];
    bool set;
} ChanSlot;

typedef struct {
    char line1[22];
    char line2[22];
    char line3[22];
    char line4[22];
} LinkModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    TextInput* text_input;
    FuriThread* worker;
    FuriStreamBuffer* rx_stream;
    FuriHalSerialHandle* serial;
    FuriMutex* lock;
    bool otg_was_on;
    bool connected;
    bool send_req;
    LinkState state;
    bool peek_again;
    bool needs_radio;
    uint32_t rx_bytes;
    uint8_t parse_state;
    uint16_t frame_len;
    uint16_t frame_got;
    uint8_t frame[FRAME_MAX];
    char node_name[NAME_MAX + 1];
    char channel_name[16];
    ChanSlot chans[CHAN_MAX];
    uint8_t chan_idx;
    uint8_t chan_scan;
    uint8_t chan_cursor;
    bool show_channels;
    HistItem hist[HIST_MAX];
    uint8_t hist_len;
    uint8_t hist_pos;
    char draft[TEXT_MAX + 1];
    uint8_t draft_len;
    char kb[TEXT_MAX + 1];
} LinkApp;

static void set_lines(LinkApp* app, const char* a, const char* b, const char* c, const char* d) {
    with_view_model(
        app->view,
        LinkModel * model,
        {
            snprintf(model->line1, sizeof(model->line1), "%s", a);
            snprintf(model->line2, sizeof(model->line2), "%s", b);
            snprintf(model->line3, sizeof(model->line3), "%s", c);
            snprintf(model->line4, sizeof(model->line4), "%s", d);
        },
        true);
}

static void copy_printable(char* dest, size_t dest_sz, const uint8_t* src, uint16_t len) {
    size_t used = 0;
    for(uint16_t i = 0; i < len && used + 1 < dest_sz; i++) {
        char ch = (char)src[i];
        if(ch == 0) break;
        if(ch < 0x20 || ch > 0x7e) ch = '?';
        dest[used++] = ch;
    }
    dest[used] = '\0';
}

static void split_two(const char* text, char* a, char* b) {
    size_t n = strlen(text);
    size_t first = n > LINE_MAX ? LINE_MAX : n;
    memcpy(a, text, first);
    a[first] = '\0';
    size_t rest = n - first;
    if(rest > LINE_MAX) rest = LINE_MAX;
    memcpy(b, text + first, rest);
    b[rest] = '\0';
}

static void format_chan(char* dest, size_t n, uint8_t idx, bool current, bool selected, const ChanSlot* slot) {
    const char* label = slot->set && slot->name[0] ? slot->name : "empty";
    snprintf(dest, n, "%c%u %.12s%s", current ? '>' : ' ', idx, label, selected ? " *" : "");
}

static void paint(LinkApp* app) {
    char top[22];
    char a[22];
    char b[22];
    char hint[22];
    char rows[3][22];
    furi_mutex_acquire(app->lock, FuriWaitForever);
    bool connected = app->connected;
    bool needs_radio = app->needs_radio;
    bool listing = app->show_channels;
    uint8_t hist_len = app->hist_len;
    uint8_t hist_pos = app->hist_pos;
    uint8_t cursor = app->chan_cursor;
    uint8_t selected = app->chan_idx;
    if(listing) {
        for(int row = 0; row < 3; row++) {
            int idx = (int)cursor + row - 1;
            if(idx < 0 || idx >= CHAN_MAX) rows[row][0] = '\0';
            else format_chan(rows[row], sizeof(rows[row]), (uint8_t)idx, idx == (int)cursor, idx == (int)selected, &app->chans[idx]);
        }
    }
    char shown[TEXT_MAX + 1];
    if(hist_len > 0 && hist_pos < hist_len) {
        snprintf(shown, sizeof(shown), "%s", app->hist[hist_pos].text);
    } else {
        shown[0] = '\0';
    }
    snprintf(top, sizeof(top), "%s", connected ? app->channel_name : "Meshcore Zero");
    if(!connected) {
        snprintf(a, sizeof(a), "Waiting for node");
        snprintf(b, sizeof(b), "rx %lu bytes", (unsigned long)app->rx_bytes);
        snprintf(hint, sizeof(hint), "Back to exit");
    } else if(hist_len > 0) {
        split_two(shown, a, b);
        snprintf(
            hint,
            sizeof(hint),
            "%.6s %u/%u L",
            app->channel_name[0] ? app->channel_name : "Ch",
            (unsigned)(hist_pos + 1),
            (unsigned)hist_len);
    } else if(needs_radio) {
        snprintf(a, sizeof(a), "Radio needs update");
        snprintf(b, sizeof(b), "to share history");
        snprintf(hint, sizeof(hint), "Left list  OK");
    } else {
        snprintf(a, sizeof(a), "No messages yet");
        snprintf(b, sizeof(b), "%s", app->channel_name);
        snprintf(hint, sizeof(hint), "Left list  OK");
    }
    char node[NAME_MAX + 1];
    snprintf(node, sizeof(node), "%s", app->node_name);
    furi_mutex_release(app->lock);

    if(listing) {
        set_lines(app, rows[0][0] ? rows[0] : "Channels", rows[1], rows[2], "OK use   Back");
    } else if(!connected) {
        set_lines(app, top, a, b, hint);
    } else {
        set_lines(app, node[0] ? node : top, a, b[0] ? b : top, hint);
    }
}

static void link_draw(Canvas* canvas, void* ctx) {
    LinkModel* model = ctx;
    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 12, model->line1);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 2, 28, model->line2);
    canvas_draw_str(canvas, 2, 42, model->line3);
    canvas_draw_str(canvas, 2, 60, model->line4);
}

static void wake_worker(LinkApp* app) {
    if(app->worker) furi_thread_flags_set(furi_thread_get_id(app->worker), EvUi);
}

static void keyboard_done(void* ctx) {
    LinkApp* app = ctx;
    size_t n = strlen(app->kb);
    if(n > TEXT_MAX) n = TEXT_MAX;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    memcpy(app->draft, app->kb, n);
    app->draft[n] = '\0';
    app->draft_len = (uint8_t)n;
    app->send_req = n > 0;
    furi_mutex_release(app->lock);
    view_dispatcher_switch_to_view(app->view_dispatcher, ViewChat);
    if(n > 0) wake_worker(app);
}

static uint32_t keyboard_back(void* ctx) {
    UNUSED(ctx);
    return ViewChat;
}

static bool link_input(InputEvent* event, void* ctx) {
    LinkApp* app = ctx;
    if(event->type != InputTypeShort && event->type != InputTypeRepeat) return false;

    if(event->key == InputKeyBack) {
        bool listing;
        furi_mutex_acquire(app->lock, FuriWaitForever);
        listing = app->show_channels;
        if(listing) app->show_channels = false;
        furi_mutex_release(app->lock);
        if(!listing) return false;
        paint(app);
        return true;
    }

    if(event->key == InputKeyUp || event->key == InputKeyDown) {
        furi_mutex_acquire(app->lock, FuriWaitForever);
        if(app->show_channels) {
            if(event->key == InputKeyUp && app->chan_cursor > 0) app->chan_cursor--;
            if(event->key == InputKeyDown && app->chan_cursor + 1 < CHAN_MAX) app->chan_cursor++;
        } else if(app->connected && app->hist_len > 0) {
            if(event->key == InputKeyUp && app->hist_pos > 0) app->hist_pos--;
            if(event->key == InputKeyDown && app->hist_pos + 1 < app->hist_len) app->hist_pos++;
        }
        furi_mutex_release(app->lock);
        paint(app);
        return true;
    }
    if(event->type != InputTypeShort) return true;

    if(event->key == InputKeyLeft) {
        bool connected;
        furi_mutex_acquire(app->lock, FuriWaitForever);
        connected = app->connected;
        if(connected && !app->show_channels) {
            app->show_channels = true;
            app->chan_cursor = app->chan_idx;
        }
        furi_mutex_release(app->lock);
        if(connected) paint(app);
        return true;
    }

    if(event->key == InputKeyOk) {
        bool connected;
        bool listing;
        bool chosen;
        const char* header = "Message";
        furi_mutex_acquire(app->lock, FuriWaitForever);
        connected = app->connected;
        listing = app->show_channels;
        chosen = false;
        if(listing && app->chans[app->chan_cursor].set) {
            app->chan_idx = app->chan_cursor;
            snprintf(app->channel_name, sizeof(app->channel_name), "%s", app->chans[app->chan_idx].name);
            app->show_channels = false;
            chosen = true;
        } else if(!listing && app->channel_name[0]) {
            header = app->channel_name;
        }
        furi_mutex_release(app->lock);
        if(!connected || (listing && !chosen)) return true;
        if(listing) {
            paint(app);
            return true;
        }
        app->kb[0] = '\0';
        text_input_set_header_text(app->text_input, header);
        view_dispatcher_switch_to_view(app->view_dispatcher, ViewKeyboard);
    }
    return true;
}

static uint32_t link_back(void* ctx) {
    UNUSED(ctx);
    return VIEW_NONE;
}

static void on_serial_rx(FuriHalSerialHandle* handle, FuriHalSerialRxEvent event, void* ctx) {
    LinkApp* app = ctx;
    if(event & FuriHalSerialRxEventData) {
        uint8_t byte = furi_hal_serial_async_rx(handle);
        furi_stream_buffer_send(app->rx_stream, &byte, 1, 0);
        furi_thread_flags_set(furi_thread_get_id(app->worker), EvRx);
    }
}

static void send_frame(LinkApp* app, const uint8_t* payload, uint16_t len) {
    uint8_t frame[3 + FRAME_MAX];
    if(len > FRAME_MAX) return;
    frame[0] = '<';
    frame[1] = len & 0xFF;
    frame[2] = (len >> 8) & 0xFF;
    memcpy(&frame[3], payload, len);
    furi_hal_serial_tx(app->serial, frame, (size_t)(3 + len));
}

static void send_app_start(LinkApp* app) {
    static const uint8_t payload[] = {
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 'F', 'l', 'i', 'p', 'p', 'e', 'r',
    };
    send_frame(app, payload, sizeof(payload));
}

static void send_get_channel(LinkApp* app, uint8_t idx) {
    uint8_t payload[2] = {CMD_GET_CHANNEL, idx};
    app->state = StChannel;
    app->chan_scan = idx;
    send_frame(app, payload, sizeof(payload));
}

static void store_channel(LinkApp* app, uint8_t idx, const char* name) {
    if(idx >= CHAN_MAX) return;
    bool listing;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    bool set = name && name[0];
    app->chans[idx].set = set;
    if(set) snprintf(app->chans[idx].name, sizeof(app->chans[idx].name), "%s", name);
    else app->chans[idx].name[0] = '\0';
    if(set && idx == app->chan_idx) {
        snprintf(app->channel_name, sizeof(app->channel_name), "%s", app->chans[idx].name);
    }
    listing = app->show_channels;
    furi_mutex_release(app->lock);
    if(listing) paint(app);
}

static void send_peek(LinkApp* app);

static void scan_next_channel(LinkApp* app) {
    if(app->chan_scan + 1 < CHAN_MAX) send_get_channel(app, (uint8_t)(app->chan_scan + 1));
    else {
        paint(app);
        send_peek(app);
    }
}

static void send_peek(LinkApp* app) {
    uint8_t payload[2] = {CMD_PEEK_RECENT, HIST_MAX};
    app->state = StPeek;
    app->peek_again = false;
    send_frame(app, payload, sizeof(payload));
}

static void hist_add(LinkApp* app, uint32_t ts, const char* text) {
    if(!text || !text[0]) return;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    for(uint8_t i = 0; i < app->hist_len; i++) {
        if(app->hist[i].ts == ts && strcmp(app->hist[i].text, text) == 0) {
            furi_mutex_release(app->lock);
            return;
        }
    }
    bool follow = (app->hist_len == 0) || (app->hist_pos + 1 >= app->hist_len);
    if(app->hist_len == HIST_MAX) {
        memmove(&app->hist[0], &app->hist[1], sizeof(HistItem) * (HIST_MAX - 1));
        app->hist_len--;
        if(app->hist_pos > 0) app->hist_pos--;
    }
    HistItem* item = &app->hist[app->hist_len++];
    item->ts = ts;
    snprintf(item->text, sizeof(item->text), "%s", text);
    if(follow) app->hist_pos = (uint8_t)(app->hist_len - 1);
    furi_mutex_release(app->lock);
    paint(app);
}

static void send_draft(LinkApp* app) {
    char text[TEXT_MAX + 1];
    uint8_t len;
    uint8_t channel;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    channel = app->chan_idx;
    len = app->draft_len;
    memcpy(text, app->draft, len);
    text[len] = '\0';
    app->draft_len = 0;
    app->draft[0] = '\0';
    app->send_req = false;
    furi_mutex_release(app->lock);
    if(len == 0) return;

    uint8_t payload[7 + TEXT_MAX];
    uint32_t timestamp = furi_hal_rtc_get_timestamp();
    payload[0] = CMD_SEND_CHANNEL_TXT_MSG;
    payload[1] = 0;
    payload[2] = channel;
    memcpy(&payload[3], &timestamp, 4);
    memcpy(&payload[7], text, len);
    app->state = StSend;
    send_frame(app, payload, (uint16_t)(7 + len));

    char shown[TEXT_MAX + 1];
    size_t used = 0;
    shown[used++] = '>';
    if(channel > 0 && channel < CHAN_MAX) {
        shown[used++] = (char)('0' + channel);
        shown[used++] = ' ';
    }
    size_t copy = len;
    if(used + copy > TEXT_MAX) copy = TEXT_MAX - used;
    memcpy(shown + used, text, copy);
    shown[used + copy] = '\0';
    hist_add(app, timestamp, shown);
}

static void show_message(LinkApp* app, const char* prefix, uint32_t ts, const uint8_t* text, uint16_t len) {
    char body[TEXT_MAX + 1];
    size_t prefix_len = strlen(prefix);
    size_t room = sizeof(body) - prefix_len;
    copy_printable(body + prefix_len, room, text, len);
    memcpy(body, prefix, prefix_len);
    hist_add(app, ts, body);
}

static uint16_t channel_text_offset(const uint8_t* frame, uint16_t len) {
    if(frame[0] == PKT_CHANNEL_MSG3) return len > 11 ? 11 : len;
    return len > 8 ? 8 : len;
}

static uint16_t contact_text_offset(const uint8_t* frame, uint16_t len) {
    uint16_t off = frame[0] == PKT_CONTACT_MSG3 ? 11 : 8;
    if(len <= off) return len;
    if(frame[off] == 2) off += 4;
    off += 5;
    return off > len ? len : off;
}

static uint32_t frame_timestamp(const uint8_t* frame, uint16_t len, bool dm, uint16_t text_off) {
    uint16_t ts_at;
    if(dm) {
        // Signed contact text has 4 extra bytes between the timestamp and the text.
        uint16_t type_at = frame[0] == PKT_CONTACT_MSG3 ? 11 : 8;
        bool signed_msg = len > type_at && frame[type_at] == 2;
        if(text_off < (signed_msg ? 8 : 4)) return 0;
        ts_at = text_off - (signed_msg ? 8 : 4);
    } else {
        if(text_off < 4) return 0;
        ts_at = text_off - 4;
    }
    uint32_t ts = 0;
    if((uint16_t)(ts_at + 4) <= len) memcpy(&ts, frame + ts_at, 4);
    return ts;
}

static void on_frame(LinkApp* app, const uint8_t* frame, uint16_t len) {
    uint8_t kind = frame[0];
    if(!app->connected && kind == PKT_SELF_INFO) {
        char name[NAME_MAX + 1] = "node";
        if(len > 58) copy_printable(name, sizeof(name), frame + 58, (uint16_t)(len - 58));
        furi_mutex_acquire(app->lock, FuriWaitForever);
        snprintf(app->node_name, sizeof(app->node_name), "%s", name);
        snprintf(app->channel_name, sizeof(app->channel_name), "Public");
        app->connected = true;
        furi_mutex_release(app->lock);
        paint(app);
        send_get_channel(app, 0);
        return;
    }

    if(kind == PKT_MSG_WAITING) {
        app->peek_again = true;
        if(app->state == StIdle) send_peek(app);
        return;
    }

    if(kind == PKT_CHANNEL_INFO && len >= 34 && app->state == StChannel) {
        char name[16];
        copy_printable(name, sizeof(name), frame + 2, 32);
        store_channel(app, frame[1], name);
        scan_next_channel(app);
        return;
    }

    if(kind == PKT_CHANNEL_MSG || kind == PKT_CHANNEL_MSG3 || kind == PKT_CONTACT_MSG ||
       kind == PKT_CONTACT_MSG3) {
        bool dm = kind == PKT_CONTACT_MSG || kind == PKT_CONTACT_MSG3;
        uint16_t off = dm ? contact_text_offset(frame, len) : channel_text_offset(frame, len);
        uint32_t ts = frame_timestamp(frame, len, dm, off);
        char prefix[6];
        prefix[0] = '\0';
        if(dm) {
            snprintf(prefix, sizeof(prefix), "DM ");
        } else {
            uint8_t msg_ch = frame[0] == PKT_CHANNEL_MSG3 ? (len > 4 ? frame[4] : 0) : (len > 1 ? frame[1] : 0);
            if(msg_ch > 0 && msg_ch < CHAN_MAX) snprintf(prefix, sizeof(prefix), "%u ", msg_ch);
        }
        show_message(app, prefix, ts, frame + off, (uint16_t)(len - off));
        return;
    }

    if(kind == PKT_NO_MORE) {
        if(app->state == StPeek) {
            furi_mutex_acquire(app->lock, FuriWaitForever);
            app->needs_radio = false;
            furi_mutex_release(app->lock);
        }
        app->state = StIdle;
        paint(app);
        if(app->peek_again) send_peek(app);
        return;
    }

    if(kind == PKT_OK && app->state == StSend) {
        app->state = StIdle;
        if(app->peek_again) send_peek(app);
        return;
    }

    if(kind == PKT_ERR && (app->state == StSend || app->state == StChannel || app->state == StPeek)) {
        if(app->state == StPeek) {
            furi_mutex_acquire(app->lock, FuriWaitForever);
            app->needs_radio = true;
            furi_mutex_release(app->lock);
            app->state = StIdle;
            paint(app);
        } else if(app->state == StChannel) {
            store_channel(app, app->chan_scan, "");
            scan_next_channel(app);
        } else {
            app->state = StIdle;
        }
    }
}

static void take_byte(LinkApp* app, uint8_t byte) {
    app->rx_bytes++;
    switch(app->parse_state) {
    case 0:
        if(byte == '>') app->parse_state = 1;
        break;
    case 1:
        app->frame_len = byte;
        app->parse_state = 2;
        break;
    case 2:
        app->frame_len |= ((uint16_t)byte) << 8;
        app->frame_got = 0;
        if(app->frame_len == 0 || app->frame_len > FRAME_MAX) app->parse_state = 0;
        else app->parse_state = 3;
        break;
    default:
        if(app->frame_got < FRAME_MAX) app->frame[app->frame_got] = byte;
        app->frame_got++;
        if(app->frame_got >= app->frame_len) {
            on_frame(app, app->frame, app->frame_len);
            app->parse_state = 0;
        }
        break;
    }
}

static int32_t link_worker(void* ctx) {
    LinkApp* app = ctx;
    uint32_t next_try = furi_get_tick() + (app->otg_was_on ? 400 : 4000);
    while(true) {
        uint32_t wait = 250;
        uint32_t now = furi_get_tick();
        if(!app->connected && now < next_try) {
            uint32_t left = next_try - now;
            if(left < wait) wait = left;
        }
        uint32_t events = furi_thread_flags_wait(EvStop | EvRx | EvUi, FuriFlagWaitAny, wait);
        if(events & FuriFlagError) {
            if(events == (uint32_t)FuriFlagErrorTimeout) events = 0;
            else break;
        }
        if(events & EvStop) break;

        uint8_t buf[64];
        size_t n;
        do {
            n = furi_stream_buffer_receive(app->rx_stream, buf, sizeof(buf), 0);
            for(size_t i = 0; i < n; i++) take_byte(app, buf[i]);
        } while(n > 0);

        bool send_req = false;
        furi_mutex_acquire(app->lock, FuriWaitForever);
        send_req = app->send_req;
        furi_mutex_release(app->lock);
        if(send_req && (app->state == StIdle || app->state == StPeek)) {
            if(app->state == StPeek) {
                // A peek reply is still coming. The flag stays set and the next idle pass sends.
            } else {
                send_draft(app);
            }
        }

        now = furi_get_tick();
        if(!app->connected && (int32_t)(now - next_try) >= 0) {
            app->state = StConnect;
            send_app_start(app);
            next_try = now + 3000;
            paint(app);
        }
    }
    return 0;
}

int32_t meshcore_zero_app(void* p) {
    UNUSED(p);
    LinkApp* app = malloc(sizeof(LinkApp));
    memset(app, 0, sizeof(LinkApp));
    app->lock = furi_mutex_alloc(FuriMutexTypeNormal);
    snprintf(app->channel_name, sizeof(app->channel_name), "Public");

    app->rx_stream = furi_stream_buffer_alloc(2048, 1);
    app->gui = furi_record_open(RECORD_GUI);
    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);

    app->view = view_alloc();
    view_set_draw_callback(app->view, link_draw);
    view_set_input_callback(app->view, link_input);
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(LinkModel));
    view_set_previous_callback(app->view, link_back);
    view_dispatcher_add_view(app->view_dispatcher, ViewChat, app->view);

    app->text_input = text_input_alloc();
    text_input_set_result_callback(
        app->text_input, keyboard_done, app, app->kb, sizeof(app->kb), false);
    text_input_set_minimum_length(app->text_input, 1);
    view_set_previous_callback(text_input_get_view(app->text_input), keyboard_back);
    view_dispatcher_add_view(
        app->view_dispatcher, ViewKeyboard, text_input_get_view(app->text_input));
    view_dispatcher_switch_to_view(app->view_dispatcher, ViewChat);

    // The Nibble's UART twitches as 5V comes up. Expansion detection treats
    // that edge as a module, takes USART, and the acquire below would fail
    // the furi_check. Disable detection before enabling 5V.
    Expansion* expansion = furi_record_open(RECORD_EXPANSION);
    expansion_disable(expansion);

    app->otg_was_on = furi_hal_power_is_otg_enabled();
    if(!app->otg_was_on) furi_hal_power_enable_otg();

    app->serial = furi_hal_serial_control_acquire(FuriHalSerialIdUsart);
    if(app->serial) {
        furi_hal_serial_init(app->serial, BAUD_RATE);
        furi_hal_serial_async_rx_start(app->serial, on_serial_rx, app, false);

        app->worker = furi_thread_alloc_ex("MeshcoreZero", 3072, link_worker, app);
        furi_thread_start(app->worker);
        paint(app);
    } else {
        set_lines(app, "Meshcore Zero", "Serial is busy", "Back to exit", "");
    }
    view_dispatcher_run(app->view_dispatcher);

    if(app->serial) {
        furi_hal_serial_async_rx_stop(app->serial);
        furi_hal_serial_deinit(app->serial);
        furi_hal_serial_control_release(app->serial);
    }
    expansion_enable(expansion);
    furi_record_close(RECORD_EXPANSION);

    if(app->worker) {
        furi_thread_flags_set(furi_thread_get_id(app->worker), EvStop);
        furi_thread_join(app->worker);
        furi_thread_free(app->worker);
    }

    view_dispatcher_remove_view(app->view_dispatcher, ViewKeyboard);
    view_dispatcher_remove_view(app->view_dispatcher, ViewChat);
    text_input_free(app->text_input);
    view_free(app->view);
    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);
    furi_stream_buffer_free(app->rx_stream);
    furi_mutex_free(app->lock);
    free(app);
    return 0;
}
