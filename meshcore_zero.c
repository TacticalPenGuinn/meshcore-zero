// Meshcore Zero is a Flipper client for a MeshCore companion on the header UART.
// The radio keeps the mesh. This app lists the eight channel slots, shows the
// messages for the slot you open, can write a new channel into an empty one,
// and can send a direct message to a contact already stored on the radio.
// History comes from a peek, which copies messages and leaves the phone's queue.

#include "sha256.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_power.h>
#include <furi_hal_random.h>
#include <expansion/expansion.h>
#include <power/power_service/power.h>
#include <storage/storage.h>
#include <gui/gui.h>
#include <gui/elements.h>
#include <gui/modules/submenu.h>
#include <gui/modules/text_input.h>
#include <gui/view_dispatcher.h>
#include <gui/view.h>
#include <notification/notification_messages.h>

#define TAG "MeshcoreZero"

// USB feeds GPIO pin 1 directly above this; OTG boost is for battery-only.
#define USB_VBUS_5V_THRESHOLD 4.5f
#define OTG_ENABLE_ATTEMPTS   10
#define OTG_ENABLE_DELAY_MS   50
// After enabling OTG, wait for Nibble boot + any SD remount before USART.
#define OTG_SETTLE_MS         1500
#define OTG_SETTLE_ALREADY_MS 200
#define UART_ACQUIRE_TRIES    8
#define UART_ACQUIRE_GAP_MS   100
// Stop hammering APP_START and offer Retry.
#define CONNECT_MAX_TRIES     5
#define CONNECT_RETRY_MS      3000
// Keep the brand splash readable even when 5V/UART are already up.
#define SPLASH_MIN_MS         2000

#define BAUD_RATE 115200
#define FRAME_MAX 176
#define NAME_MAX  20
#define TEXT_MAX  40
#define LINE_MAX  21

#define BOOT_LOG_PATH APP_DATA_PATH("boot.log")

#define CMD_SEND_TXT_MSG         2
#define CMD_SEND_CHANNEL_TXT_MSG 3
#define CMD_GET_CONTACTS         4
// Deletes the oldest queued message. The phone syncs that way. This app must not send it.
#define CMD_SYNC_NEXT_MESSAGE 10
#define CMD_GET_CHANNEL       31
#define CMD_SET_CHANNEL       32
#define CMD_PEEK_RECENT       67
// Flipper → radio: host battery for the Nibble UI (radio freshness ~90s).
#define CMD_SET_HOST_BATTERY  68

#define HIST_MAX          12
#define CHAN_MAX          8
#define CONTACT_MAX       16
#define PUB_PREFIX_LEN    6
#define SHOWN_NAME_LEN    16
#define RADIO_NAME_LEN    32
#define SECRET_LEN        16
#define CONTACT_FRAME_MIN 148
// Radio replies that never arrive would leave the link busy forever.
#define LINK_TIMEOUT_MS   4000
// Keep host battery fresh on the radio (window is 90s).
#define HOST_BATT_INTERVAL_MS 20000
// Incoming-message haptic length (stock single_vibro is only 100ms).
#define BUZZ_MS               175
// Cooldown avoids peek/burst spam.
#define BUZZ_COOLDOWN_MS      1000

#define PKT_OK             0x00
#define PKT_ERR            0x01
#define PKT_CONTACTS_START 0x02
#define PKT_CONTACT        0x03
#define PKT_END_CONTACTS   0x04
#define PKT_SELF_INFO      0x05
#define PKT_SENT           0x06
#define PKT_CONTACT_MSG    0x07
#define PKT_CHANNEL_MSG    0x08
#define PKT_NO_MORE        0x0A
#define PKT_CONTACT_MSG3   0x10
#define PKT_CHANNEL_MSG3   0x11
#define PKT_CHANNEL_INFO   0x12
#define PKT_MSG_WAITING    0x83

typedef enum {
    ViewChat,
    ViewKeyboard,
    ViewType,
} AppView;

typedef enum {
    KindPublic = 0,
    KindHashtag,
    KindPrivate,
} ChanKind;

typedef enum {
    EvStop = (1 << 0),
    EvRx = (1 << 1),
    EvUi = (1 << 2),
} Ev;

typedef enum {
    StConnect,
    StChannel,
    StContacts,
    StPeek,
    StSend,
    StAdd,
    StIdle,
} LinkState;

typedef enum {
    WaitForMark,
    WaitLenLow,
    WaitLenHigh,
    ReadBody,
} FrameParse;

typedef struct {
    char text[TEXT_MAX + 1];
    uint32_t ts;
} HistItem;

typedef struct {
    HistItem items[HIST_MAX];
    uint8_t count;
    uint8_t cursor;
} ChannelLog;

typedef struct {
    char name[SHOWN_NAME_LEN];
    bool filled;
} ChannelSlot;

// A contact already on the radio. Only the name and key prefix are kept here.
typedef struct {
    char name[SHOWN_NAME_LEN];
    uint8_t pub[PUB_PREFIX_LEN];
    bool filled;
} ContactSlot;

// What OK on an empty slot is about to write. The radio stores name plus secret.
typedef struct {
    bool typing_name;
    bool save_pending;
    ChanKind kind;
    uint8_t slot;
    char name[RADIO_NAME_LEN];
    uint8_t key[SECRET_LEN];
} NewChannel;

typedef struct {
    char title[22];
    char body1[22];
    char body2[22];
    // Flipper-standard bottom chrome labels (empty = hidden).
    char btn_left[8];
    char btn_center[10];
    char btn_right[8];
    // Optional status above the buttons, e.g. "3/12" or a short notice.
    char status[22];
    // Bit0 = body1 selected, bit1 = body2 selected (inverted list row).
    uint8_t hl_mask;
    uint8_t scroll_pos;
    uint8_t scroll_total;
    // Startup brand screen (no chrome) until the connect UI is ready.
    bool splash;
} LinkModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    TextInput* text_input;
    Submenu* submenu;
    FuriThread* worker;
    FuriStreamBuffer* rx_stream;
    FuriHalSerialHandle* serial;
    FuriMutex* lock;
    Expansion* expansion;
    Storage* storage;
    NotificationApp* notifications;

    bool otg_was_on;
    bool connected;
    bool connect_paused;
    bool connect_kick;
    // Non-zero while the startup splash must stay exclusive on screen.
    uint32_t splash_until;
    uint8_t connect_tries;
    bool send_req;
    bool send_is_dm;
    bool contacts_req;
    bool peek_again;
    bool needs_radio;
    bool host_batt_now;
    // After the first history peek, buzz once per new channel/DM arrival.
    bool buzz_armed;
    LinkState state;
    uint32_t wait_deadline;
    uint32_t host_batt_next;
    uint32_t buzz_at;
    uint32_t rx_bytes;
    FrameParse parse;
    uint16_t frame_len;
    uint16_t frame_got;
    uint8_t frame[FRAME_MAX];

    char node_name[NAME_MAX + 1];
    char channel_name[SHOWN_NAME_LEN];
    ChannelSlot channel[CHAN_MAX];
    uint8_t open_idx;
    uint8_t scan_idx;
    uint8_t list_cursor;
    bool list_open;
    char notice[22];
    ChannelLog log[CHAN_MAX];
    NewChannel new_channel;

    ContactSlot contact[CONTACT_MAX];
    uint8_t contact_count;
    uint8_t contact_cursor;
    bool contacts_open;
    bool contacts_ready;
    bool dm_mode;
    uint8_t dm_idx;
    ChannelLog dm_log;
    uint8_t dm_pub[PUB_PREFIX_LEN];
    char dm_name[SHOWN_NAME_LEN];

    char draft[TEXT_MAX + 1];
    uint8_t draft_len;
    char kb[TEXT_MAX + 1];
} LinkApp;

// Well-known Public channel key. Base64 form: izOH6cXN6mrJ5e26oRXNcg==
static const uint8_t PUBLIC_CHANNEL_KEY[SECRET_LEN] = {
    0x8b, 0x33, 0x87, 0xe9, 0xc5, 0xcd, 0xea, 0x6a,
    0xc9, 0xe5, 0xed, 0xba, 0xa1, 0x15, 0xcd, 0x72,
};

// Vibro only — longer than stock sequence_single_vibro (100ms), no sound/LED.
static const NotificationMessage message_delay_buzz = {
    .type = NotificationMessageTypeDelay,
    .data.delay.length = BUZZ_MS,
};

static const NotificationSequence sequence_msg_buzz = {
    &message_vibro_on,
    &message_delay_buzz,
    &message_vibro_off,
    NULL,
};

static void set_screen(LinkApp* app, const LinkModel* src) {
    with_view_model(
        app->view,
        LinkModel * model,
        { *model = *src; },
        true);
}

static void set_lines(LinkApp* app, const char* a, const char* b, const char* c, const char* d) {
    LinkModel screen;
    memset(&screen, 0, sizeof(screen));
    snprintf(screen.title, sizeof(screen.title), "%s", a);
    snprintf(screen.body1, sizeof(screen.body1), "%s", b);
    snprintf(screen.body2, sizeof(screen.body2), "%s", c);
    // Legacy path: one status line, no button chrome (Back is the physical key).
    if(d && d[0]) snprintf(screen.status, sizeof(screen.status), "%s", d);
    set_screen(app, &screen);
}

// Cover the blank title-rule flash while 5V settles and UART is claimed.
static void show_splash(LinkApp* app) {
    LinkModel screen;
    memset(&screen, 0, sizeof(screen));
    screen.splash = true;
    snprintf(screen.title, sizeof(screen.title), "Meshcore zero");
    set_screen(app, &screen);
}

static void splash_begin(LinkApp* app) {
    app->splash_until = furi_get_tick() + SPLASH_MIN_MS;
    show_splash(app);
}

// Block until the minimum splash time has elapsed, then allow paint/set_lines.
static void splash_hold_remaining(LinkApp* app) {
    if(!app->splash_until) return;
    uint32_t now = furi_get_tick();
    if((int32_t)(app->splash_until - now) > 0) {
        furi_delay_ms(app->splash_until - now);
    }
    app->splash_until = 0;
}

// True while splash must own the canvas (worker paint must not show Connecting).
static bool splash_holding(LinkApp* app) {
    if(!app->splash_until) return false;
    return (int32_t)(app->splash_until - furi_get_tick()) > 0;
}

static void format_chat_title(char* dest, size_t size, bool dm, const char* name) {
    if(dm) {
        if(name && name[0] == '@') snprintf(dest, size, "%s", name);
        else snprintf(dest, size, "@%s", name && name[0] ? name : "Direct");
        return;
    }
    snprintf(dest, size, "%s", name && name[0] ? name : "Channel");
}

static void set_channel_chat_buttons(LinkModel* out) {
    snprintf(out->btn_left, sizeof(out->btn_left), "Ch");
    snprintf(out->btn_center, sizeof(out->btn_center), "Write");
    snprintf(out->btn_right, sizeof(out->btn_right), "DM");
}

static void set_dm_chat_buttons(LinkModel* out) {
    // Left returns to the contact list; Right is unused on a DM thread.
    snprintf(out->btn_left, sizeof(out->btn_left), "Back");
    snprintf(out->btn_center, sizeof(out->btn_center), "Write");
}

static void set_msg_status(LinkModel* out, uint8_t pos, uint8_t count) {
    if(count > 0) {
        snprintf(out->status, sizeof(out->status), "%u/%u", (unsigned)(pos + 1), (unsigned)count);
    }
}

static void link_set_state(LinkApp* app, LinkState state) {
    app->state = state;
    if(state == StIdle) {
        app->wait_deadline = 0;
    } else {
        app->wait_deadline = furi_get_tick() + LINK_TIMEOUT_MS;
    }
}

static void link_bump_wait(LinkApp* app) {
    if(app->state != StIdle) app->wait_deadline = furi_get_tick() + LINK_TIMEOUT_MS;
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

static void split_two(const char* text, char* top, char* bottom) {
    size_t len = strlen(text);
    size_t first = len > LINE_MAX ? LINE_MAX : len;
    memcpy(top, text, first);
    top[first] = '\0';
    size_t rest = len - first;
    if(rest > LINE_MAX) rest = LINE_MAX;
    memcpy(bottom, text + first, rest);
    bottom[rest] = '\0';
}

static void wake_worker(LinkApp* app) {
    if(app->worker) furi_thread_flags_set(furi_thread_get_id(app->worker), EvUi);
}

static bool gpio_5v_present(void) {
    return furi_hal_power_is_otg_enabled() ||
           furi_hal_power_get_usb_voltage() >= USB_VBUS_5V_THRESHOLD;
}

// Breadcrumbs on SD survive a reboot. Last line = last step before a crash.
static void boot_log(Storage* storage, const char* step) {
    if(!storage || !step) return;
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, BOOT_LOG_PATH, FSAM_WRITE, FSOM_OPEN_APPEND)) {
        char line[96];
        snprintf(
            line,
            sizeof(line),
            "%lu %s\n",
            (unsigned long)furi_get_tick(),
            step);
        storage_file_write(file, line, strlen(line));
        storage_file_sync(file);
    }
    storage_file_close(file);
    storage_file_free(file);
}

static void boot_log_reset(Storage* storage) {
    if(!storage) return;
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, BOOT_LOG_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        const char* line = "0 start\n";
        storage_file_write(file, line, strlen(line));
        storage_file_sync(file);
    }
    storage_file_close(file);
    storage_file_free(file);
}

// Ask the power service for GPIO 5V. On USB the boost is postponed, but pin 1
// is already live from VBUS. Leave the request set so 5V stays on after exit.
static bool ensure_gpio_5v(Power* power) {
    if(gpio_5v_present()) {
        if(!power_is_otg_enabled(power)) power_enable_otg(power, true);
        return true;
    }

    power_enable_otg(power, true);
    for(uint8_t i = 0; i < OTG_ENABLE_ATTEMPTS; i++) {
        if(gpio_5v_present()) return true;
        furi_delay_ms(OTG_ENABLE_DELAY_MS);
    }
    return gpio_5v_present();
}

// OTG inrush on battery can remount the SD card; that reloads expansion
// settings and re-arms USART detection even after expansion_disable().
static void keep_expansion_off(LinkApp* app) {
    if(app->expansion) expansion_disable(app->expansion);
}

static bool key_is_blank(const uint8_t key[SECRET_LEN]) {
    for(size_t i = 0; i < SECRET_LEN; i++) {
        if(key[i] != 0) return false;
    }
    return true;
}

static void fill_private_key(uint8_t key[SECRET_LEN]) {
    furi_hal_random_fill_buf(key, SECRET_LEN);
    // An all-zero secret is how a channel is deleted. Never write that by accident.
    if(key_is_blank(key)) key[0] = 1;
}

static void hashtag_key(const char* name, uint8_t key[SECRET_LEN]) {
    sha256_first16((const uint8_t*)name, strlen(name), key);
    if(key_is_blank(key)) key[0] = 1;
}

// The letter keyboard cannot type '#'. Hashtag names always include it, and the
// key is the hash of that full name, so "#test" and "test" are different channels.
static void build_typed_channel(LinkApp* app, char name[SHOWN_NAME_LEN], uint8_t key[SECRET_LEN]) {
    memset(name, 0, SHOWN_NAME_LEN);
    if(app->new_channel.kind == KindHashtag) {
        const char* body = app->kb;
        if(body[0] == '#') body++;
        size_t len = strlen(body);
        if(len > SHOWN_NAME_LEN - 2) len = SHOWN_NAME_LEN - 2;
        name[0] = '#';
        memcpy(name + 1, body, len);
        hashtag_key(name, key);
        return;
    }
    size_t len = strlen(app->kb);
    if(len > SHOWN_NAME_LEN - 1) len = SHOWN_NAME_LEN - 1;
    memcpy(name, app->kb, len);
    fill_private_key(key);
}

static void queue_channel(LinkApp* app, const char* name, const uint8_t key[SECRET_LEN]) {
    furi_mutex_acquire(app->lock, FuriWaitForever);
    size_t len = strlen(name);
    if(len > SHOWN_NAME_LEN - 1) len = SHOWN_NAME_LEN - 1;
    memset(app->new_channel.name, 0, sizeof(app->new_channel.name));
    memcpy(app->new_channel.name, name, len);
    memcpy(app->new_channel.key, key, SECRET_LEN);
    app->new_channel.slot = app->list_cursor;
    app->new_channel.save_pending = true;
    app->new_channel.typing_name = false;
    app->notice[0] = '\0';
    furi_mutex_release(app->lock);
    view_dispatcher_switch_to_view(app->view_dispatcher, ViewChat);
    wake_worker(app);
}

static void type_chosen(void* ctx, uint32_t index) {
    LinkApp* app = ctx;
    if(index == KindPublic) {
        queue_channel(app, "Public", PUBLIC_CHANNEL_KEY);
        return;
    }
    furi_mutex_acquire(app->lock, FuriWaitForever);
    app->new_channel.kind = (ChanKind)index;
    app->new_channel.typing_name = true;
    furi_mutex_release(app->lock);
    app->kb[0] = '\0';
    const char* header = index == KindHashtag ? "Name after #" : "Channel name";
    text_input_set_header_text(app->text_input, header);
    view_dispatcher_switch_to_view(app->view_dispatcher, ViewKeyboard);
}

static uint32_t type_back(void* ctx) {
    LinkApp* app = ctx;
    app->new_channel.typing_name = false;
    return ViewChat;
}

static void keyboard_done(void* ctx) {
    LinkApp* app = ctx;
    if(app->new_channel.typing_name) {
        char name[SHOWN_NAME_LEN];
        uint8_t key[SECRET_LEN];
        build_typed_channel(app, name, key);
        queue_channel(app, name, key);
        return;
    }

    size_t len = strlen(app->kb);
    if(len > TEXT_MAX) len = TEXT_MAX;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    memcpy(app->draft, app->kb, len);
    app->draft[len] = '\0';
    app->draft_len = (uint8_t)len;
    app->send_is_dm = app->dm_mode;
    app->send_req = len > 0;
    furi_mutex_release(app->lock);
    view_dispatcher_switch_to_view(app->view_dispatcher, ViewChat);
    if(len > 0) wake_worker(app);
}

static uint32_t keyboard_back(void* ctx) {
    LinkApp* app = ctx;
    if(!app->new_channel.typing_name) return ViewChat;
    app->new_channel.typing_name = false;
    return ViewType;
}

static void format_slot_row(char* dest, size_t size, uint8_t idx, bool open, const ChannelSlot* slot) {
    const char* label = slot->filled && slot->name[0] ? slot->name : "empty";
    snprintf(dest, size, "%u %.13s%s", idx, label, open ? "*" : "");
}

static void format_contact_row(char* dest, size_t size, bool open, const ContactSlot* slot) {
    const char* label = slot->filled && slot->name[0] ? slot->name : "?";
    snprintf(dest, size, "%.18s%s", label, open ? "*" : "");
}

static void build_list_screen(LinkApp* app, LinkModel* out) {
    memset(out, 0, sizeof(*out));
    uint8_t filled = 0;
    for(uint8_t i = 0; i < CHAN_MAX; i++) {
        if(app->channel[i].filled) filled++;
    }
    snprintf(out->title, sizeof(out->title), "Channels %u/%u", (unsigned)filled, (unsigned)CHAN_MAX);

    uint8_t cursor = app->list_cursor;
    // Two-row window around the cursor keeps a fixed title line.
    uint8_t first = cursor > 0 ? (uint8_t)(cursor - 1) : 0;
    if(first + 1 >= CHAN_MAX) first = (uint8_t)(CHAN_MAX - 2);

    bool open0 = !app->dm_mode && first == app->open_idx;
    bool open1 = !app->dm_mode && (uint8_t)(first + 1) == app->open_idx;
    format_slot_row(out->body1, sizeof(out->body1), first, open0, &app->channel[first]);
    format_slot_row(
        out->body2, sizeof(out->body2), (uint8_t)(first + 1), open1, &app->channel[first + 1]);
    if(cursor == first) out->hl_mask |= 1;
    if(cursor == first + 1) out->hl_mask |= 2;

    if(app->notice[0]) {
        snprintf(out->status, sizeof(out->status), "%s", app->notice);
    }
    snprintf(
        out->btn_center,
        sizeof(out->btn_center),
        "%s",
        app->channel[cursor].filled ? "Open" : "Add");
    snprintf(out->btn_right, sizeof(out->btn_right), "Back");

    out->scroll_pos = cursor;
    out->scroll_total = CHAN_MAX;
}

static void build_contacts_screen(LinkApp* app, LinkModel* out) {
    memset(out, 0, sizeof(*out));
    snprintf(out->btn_left, sizeof(out->btn_left), "Back");
    if(!app->contacts_ready) {
        snprintf(out->title, sizeof(out->title), "Contacts");
        snprintf(out->body1, sizeof(out->body1), "Loading...");
        return;
    }
    if(app->contact_count == 0) {
        snprintf(out->title, sizeof(out->title), "Contacts");
        snprintf(out->body1, sizeof(out->body1), "No contacts yet");
        snprintf(out->body2, sizeof(out->body2), "Add via phone app");
        return;
    }

    uint8_t cursor = app->contact_cursor;
    if(cursor >= app->contact_count) cursor = (uint8_t)(app->contact_count - 1);
    snprintf(
        out->title,
        sizeof(out->title),
        "Contacts %u/%u",
        (unsigned)(cursor + 1),
        (unsigned)app->contact_count);

    if(app->contact_count == 1) {
        bool open = app->dm_mode && cursor == app->dm_idx;
        format_contact_row(out->body1, sizeof(out->body1), open, &app->contact[0]);
        out->hl_mask = 1;
    } else {
        uint8_t first = cursor > 0 ? (uint8_t)(cursor - 1) : 0;
        if(first + 1 >= app->contact_count) first = (uint8_t)(app->contact_count - 2);
        bool open0 = app->dm_mode && first == app->dm_idx;
        bool open1 = app->dm_mode && (uint8_t)(first + 1) == app->dm_idx;
        format_contact_row(out->body1, sizeof(out->body1), open0, &app->contact[first]);
        format_contact_row(out->body2, sizeof(out->body2), open1, &app->contact[first + 1]);
        if(cursor == first) out->hl_mask |= 1;
        if(cursor == first + 1) out->hl_mask |= 2;
    }

    if(app->notice[0]) snprintf(out->status, sizeof(out->status), "%s", app->notice);
    snprintf(out->btn_center, sizeof(out->btn_center), "Open");

    out->scroll_pos = cursor;
    out->scroll_total = app->contact_count;
}

static void build_chat_screen(LinkApp* app, LinkModel* out) {
    memset(out, 0, sizeof(*out));
    if(!app->connected) {
        snprintf(out->title, sizeof(out->title), "Meshcore Zero");
        if(app->connect_paused) {
            snprintf(out->body1, sizeof(out->body1), "Radio not found");
            snprintf(out->body2, sizeof(out->body2), "Check 5V / wiring");
            snprintf(out->btn_center, sizeof(out->btn_center), "Retry");
        } else {
            snprintf(out->body1, sizeof(out->body1), "Connecting...");
            if(app->rx_bytes > 0) {
                snprintf(
                    out->body2,
                    sizeof(out->body2),
                    "rx %lu B",
                    (unsigned long)app->rx_bytes);
            } else {
                snprintf(out->body2, sizeof(out->body2), "Powering radio");
            }
        }
        return;
    }

    if(app->dm_mode) {
        format_chat_title(out->title, sizeof(out->title), true, app->dm_name);
        uint8_t count = app->dm_log.count;
        uint8_t pos = app->dm_log.cursor;
        if(count > 0 && pos < count) {
            split_two(app->dm_log.items[pos].text, out->body1, out->body2);
            if(!out->body2[0]) snprintf(out->body2, sizeof(out->body2), " ");
        } else {
            snprintf(out->body1, sizeof(out->body1), "No messages yet");
        }
        if(app->notice[0]) snprintf(out->status, sizeof(out->status), "%s", app->notice);
        else set_msg_status(out, pos, count);
        set_dm_chat_buttons(out);
        out->scroll_pos = pos;
        out->scroll_total = count;
        return;
    }

    const char* name = app->channel_name;
    if(!name[0]) name = app->node_name[0] ? app->node_name : "Channel";
    format_chat_title(out->title, sizeof(out->title), false, name);

    uint8_t idx = app->open_idx;
    uint8_t count = idx < CHAN_MAX ? app->log[idx].count : 0;
    uint8_t pos = idx < CHAN_MAX ? app->log[idx].cursor : 0;
    if(count > 0 && pos < count) {
        split_two(app->log[idx].items[pos].text, out->body1, out->body2);
        if(!out->body2[0]) snprintf(out->body2, sizeof(out->body2), " ");
    } else if(app->needs_radio) {
        snprintf(out->body1, sizeof(out->body1), "Radio needs update");
        snprintf(out->body2, sizeof(out->body2), "to share history");
    } else {
        snprintf(out->body1, sizeof(out->body1), "No messages yet");
    }
    if(app->notice[0]) snprintf(out->status, sizeof(out->status), "%s", app->notice);
    else set_msg_status(out, pos, count);
    set_channel_chat_buttons(out);
    out->scroll_pos = pos;
    out->scroll_total = count;
}

static void paint(LinkApp* app) {
    // Keep splash exclusive until the hold ends so Connecting never draws over it.
    if(splash_holding(app)) {
        show_splash(app);
        return;
    }
    app->splash_until = 0;

    LinkModel screen;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    if(app->contacts_open) build_contacts_screen(app, &screen);
    else if(app->list_open) build_list_screen(app, &screen);
    else build_chat_screen(app, &screen);
    furi_mutex_release(app->lock);
    set_screen(app, &screen);
}

static void draw_body_row(Canvas* canvas, int32_t y, const char* text, bool selected) {
    if(!text[0]) return;
    if(selected) {
        canvas_draw_box(canvas, 0, y - 9, 122, 11);
        canvas_invert_color(canvas);
        canvas_draw_str(canvas, 2, y, text);
        canvas_invert_color(canvas);
        return;
    }
    canvas_draw_str(canvas, 2, y, text);
}

static void link_draw(Canvas* canvas, void* ctx) {
    LinkModel* model = ctx;
    canvas_clear(canvas);

    if(model->splash) {
        // Centered brand only — FontKeyboard (profont11) is the tallest stock
        // letter font; FontBigNumbers is digits-only. No title rule / subtitle.
        canvas_set_font(canvas, FontKeyboard);
        canvas_draw_str_aligned(canvas, 64, 32, AlignCenter, AlignCenter, model->title);
        return;
    }

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, model->title);
    canvas_draw_line(canvas, 0, 12, 128, 12);

    canvas_set_font(canvas, FontSecondary);
    draw_body_row(canvas, 26, model->body1, (model->hl_mask & 1) != 0);
    draw_body_row(canvas, 39, model->body2, (model->hl_mask & 2) != 0);

    if(model->status[0]) {
        canvas_draw_str_aligned(canvas, 64, 50, AlignCenter, AlignBottom, model->status);
    }

    // Match Flipper's usual bottom chrome: labels sit on the physical keys.
    if(model->btn_left[0]) elements_button_left(canvas, model->btn_left);
    if(model->btn_center[0]) elements_button_center(canvas, model->btn_center);
    if(model->btn_right[0]) elements_button_right(canvas, model->btn_right);

    if(model->scroll_total > 1) {
        elements_scrollbar(canvas, model->scroll_pos, model->scroll_total);
    }
}

static bool open_contacts_list(LinkApp* app, bool* wake) {
    app->list_open = false;
    app->contacts_open = true;
    app->notice[0] = '\0';
    if(app->contact_count > 0 && app->contact_cursor >= app->contact_count) {
        app->contact_cursor = (uint8_t)(app->contact_count - 1);
    }
    if(!app->contacts_ready) {
        app->contacts_req = true;
        *wake = true;
    }
    return true;
}

static bool on_back(LinkApp* app) {
    bool stay;
    bool wake = false;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    if(app->contacts_open) {
        // Leave contacts for the main channel chat.
        app->contacts_open = false;
        app->dm_mode = false;
        app->notice[0] = '\0';
        stay = true;
    } else if(app->list_open) {
        app->list_open = false;
        app->notice[0] = '\0';
        stay = true;
    } else if(app->dm_mode) {
        // One level up: back to the contact list.
        open_contacts_list(app, &wake);
        stay = true;
    } else {
        stay = false;
    }
    furi_mutex_release(app->lock);
    if(!stay) return false;
    paint(app);
    if(wake) wake_worker(app);
    return true;
}

static bool on_scroll(LinkApp* app, InputKey key) {
    furi_mutex_acquire(app->lock, FuriWaitForever);
    if(app->contacts_open) {
        app->notice[0] = '\0';
        if(key == InputKeyUp && app->contact_cursor > 0) app->contact_cursor--;
        if(key == InputKeyDown && app->contact_count > 0 &&
           app->contact_cursor + 1 < app->contact_count) {
            app->contact_cursor++;
        }
    } else if(app->list_open) {
        app->notice[0] = '\0';
        if(key == InputKeyUp && app->list_cursor > 0) app->list_cursor--;
        if(key == InputKeyDown && app->list_cursor + 1 < CHAN_MAX) app->list_cursor++;
    } else if(app->dm_mode && app->dm_log.count > 0) {
        ChannelLog* log = &app->dm_log;
        if(key == InputKeyUp && log->cursor > 0) log->cursor--;
        if(key == InputKeyDown && log->cursor + 1 < log->count) log->cursor++;
    } else if(app->connected && app->open_idx < CHAN_MAX && app->log[app->open_idx].count > 0) {
        ChannelLog* log = &app->log[app->open_idx];
        if(key == InputKeyUp && log->cursor > 0) log->cursor--;
        if(key == InputKeyDown && log->cursor + 1 < log->count) log->cursor++;
    }
    furi_mutex_release(app->lock);
    paint(app);
    return true;
}

static bool on_left(LinkApp* app) {
    bool connected;
    bool wake = false;
    bool redraw = false;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    connected = app->connected;
    if(connected) {
        if(app->contacts_open) {
            // Contacts Left "Back" → main channel chat.
            app->contacts_open = false;
            app->dm_mode = false;
            app->notice[0] = '\0';
            redraw = true;
        } else if(app->list_open) {
            // Left is unused on the channel list.
        } else if(app->dm_mode) {
            // DM Left "Back" → contact list.
            open_contacts_list(app, &wake);
            redraw = true;
        } else {
            // Channel chat Left "Ch" → channel list.
            app->contacts_open = false;
            app->list_open = true;
            app->list_cursor = app->open_idx;
            app->notice[0] = '\0';
            redraw = true;
        }
    }
    furi_mutex_release(app->lock);
    if(redraw) paint(app);
    if(wake) wake_worker(app);
    return true;
}

static bool on_right(LinkApp* app) {
    bool connected;
    bool wake = false;
    bool redraw = false;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    connected = app->connected;
    if(connected) {
        if(app->list_open) {
            // Channel list Right "Back" → main channel chat.
            app->list_open = false;
            app->notice[0] = '\0';
            redraw = true;
        } else if(app->contacts_open || app->dm_mode) {
            // Right is unused on contacts and DM threads.
        } else {
            // Channel chat Right "DM" → contact list.
            open_contacts_list(app, &wake);
            redraw = true;
        }
    }
    furi_mutex_release(app->lock);
    if(redraw) paint(app);
    if(wake) wake_worker(app);
    return true;
}

static bool on_ok(LinkApp* app) {
    bool connected;
    bool listing;
    bool contacts;
    bool opened;
    bool compose;
    bool retry = false;
    char header[SHOWN_NAME_LEN];
    furi_mutex_acquire(app->lock, FuriWaitForever);
    connected = app->connected;
    listing = app->list_open;
    contacts = app->contacts_open;
    opened = false;
    compose = false;
    header[0] = '\0';
    app->notice[0] = '\0';

    if(!connected) {
        if(app->connect_paused) {
            app->connect_paused = false;
            app->connect_tries = 0;
            app->connect_kick = true;
            retry = true;
        }
        furi_mutex_release(app->lock);
        if(retry) {
            paint(app);
            wake_worker(app);
        }
        return true;
    }

    if(contacts && app->contacts_ready && app->contact_count > 0 &&
       app->contact_cursor < app->contact_count &&
       app->contact[app->contact_cursor].filled) {
        ContactSlot* slot = &app->contact[app->contact_cursor];
        bool same = app->dm_mode && app->dm_idx == app->contact_cursor &&
                    memcmp(app->dm_pub, slot->pub, PUB_PREFIX_LEN) == 0;
        app->dm_mode = true;
        app->dm_idx = app->contact_cursor;
        memcpy(app->dm_pub, slot->pub, PUB_PREFIX_LEN);
        snprintf(app->dm_name, sizeof(app->dm_name), "%s", slot->name);
        if(!same) {
            memset(&app->dm_log, 0, sizeof(app->dm_log));
        } else if(app->dm_log.count > 0) {
            app->dm_log.cursor = (uint8_t)(app->dm_log.count - 1);
        }
        app->contacts_open = false;
        opened = true;
    } else if(listing && app->channel[app->list_cursor].filled) {
        app->dm_mode = false;
        app->open_idx = app->list_cursor;
        snprintf(app->channel_name, sizeof(app->channel_name), "%s", app->channel[app->open_idx].name);
        ChannelLog* log = &app->log[app->open_idx];
        if(log->count > 0) log->cursor = (uint8_t)(log->count - 1);
        app->list_open = false;
        opened = true;
    } else if(!listing && !contacts) {
        compose = true;
        if(app->dm_mode && app->dm_name[0]) {
            snprintf(header, sizeof(header), "%s", app->dm_name);
        } else if(app->channel_name[0]) {
            snprintf(header, sizeof(header), "%s", app->channel_name);
        } else {
            snprintf(header, sizeof(header), "Message");
        }
    }
    furi_mutex_release(app->lock);
    if((listing || contacts) && opened) {
        paint(app);
        return true;
    }
    if(listing) {
        submenu_set_selected_item(app->submenu, KindPublic);
        view_dispatcher_switch_to_view(app->view_dispatcher, ViewType);
        return true;
    }
    if(contacts) return true;
    if(!compose) return true;
    app->kb[0] = '\0';
    text_input_set_header_text(app->text_input, header);
    view_dispatcher_switch_to_view(app->view_dispatcher, ViewKeyboard);
    return true;
}

static bool link_input(InputEvent* event, void* ctx) {
    LinkApp* app = ctx;
    if(event->type != InputTypeShort && event->type != InputTypeRepeat) return false;
    if(event->key == InputKeyBack) return on_back(app);
    if(event->key == InputKeyUp || event->key == InputKeyDown) return on_scroll(app, event->key);
    if(event->type != InputTypeShort) return true;
    if(event->key == InputKeyLeft) return on_left(app);
    if(event->key == InputKeyRight) return on_right(app);
    if(event->key == InputKeyOk) return on_ok(app);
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
    if(!app->serial || len > FRAME_MAX) return;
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
    link_set_state(app, StChannel);
    app->scan_idx = idx;
    send_frame(app, payload, sizeof(payload));
}

static void store_channel(LinkApp* app, uint8_t idx, const char* name) {
    if(idx >= CHAN_MAX) return;
    bool listing;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    bool filled = name && name[0];
    app->channel[idx].filled = filled;
    if(filled) snprintf(app->channel[idx].name, sizeof(app->channel[idx].name), "%s", name);
    else app->channel[idx].name[0] = '\0';
    if(filled && idx == app->open_idx) {
        snprintf(app->channel_name, sizeof(app->channel_name), "%s", app->channel[idx].name);
    }
    listing = app->list_open;
    furi_mutex_release(app->lock);
    if(listing) paint(app);
}

static void send_peek(LinkApp* app) {
    uint8_t payload[2] = {CMD_PEEK_RECENT, HIST_MAX};
    link_set_state(app, StPeek);
    app->peek_again = false;
    send_frame(app, payload, sizeof(payload));
}

// Fire-and-forget: OK/ERR is ignored so this never steals the link state.
static void send_host_battery(LinkApp* app) {
    uint8_t pct = furi_hal_power_get_pct();
    if(pct > 100) pct = 100;
    float volts = furi_hal_power_get_battery_voltage(FuriHalPowerICFuelGauge);
    uint16_t mv = 0;
    if(volts > 0.0f) {
        uint32_t scaled = (uint32_t)(volts * 1000.0f + 0.5f);
        if(scaled > 0xFFFF) scaled = 0xFFFF;
        mv = (uint16_t)scaled;
    }
    uint8_t payload[4];
    payload[0] = CMD_SET_HOST_BATTERY;
    payload[1] = pct;
    payload[2] = (uint8_t)(mv & 0xFF);
    payload[3] = (uint8_t)((mv >> 8) & 0xFF);
    send_frame(app, payload, sizeof(payload));
    app->host_batt_now = false;
    app->host_batt_next = furi_get_tick() + HOST_BATT_INTERVAL_MS;
}

static void send_get_contacts(LinkApp* app) {
    uint8_t payload[1] = {CMD_GET_CONTACTS};
    furi_mutex_acquire(app->lock, FuriWaitForever);
    app->contacts_req = false;
    app->contacts_ready = false;
    app->contact_count = 0;
    app->contact_cursor = 0;
    memset(app->contact, 0, sizeof(app->contact));
    furi_mutex_release(app->lock);
    link_set_state(app, StContacts);
    send_frame(app, payload, sizeof(payload));
    paint(app);
}

static void scan_next_channel(LinkApp* app) {
    if(app->scan_idx + 1 < CHAN_MAX) send_get_channel(app, (uint8_t)(app->scan_idx + 1));
    else {
        paint(app);
        send_get_contacts(app);
    }
}

static bool log_add(ChannelLog* log, uint32_t ts, const char* text) {
    if(!text || !text[0]) return false;
    for(uint8_t i = 0; i < log->count; i++) {
        if(log->items[i].ts == ts && strcmp(log->items[i].text, text) == 0) return false;
    }
    bool follow_tail = (log->count == 0) || (log->cursor + 1 >= log->count);
    if(log->count == HIST_MAX) {
        memmove(&log->items[0], &log->items[1], sizeof(HistItem) * (HIST_MAX - 1));
        log->count--;
        if(log->cursor > 0) log->cursor--;
    }
    HistItem* item = &log->items[log->count++];
    item->ts = ts;
    snprintf(item->text, sizeof(item->text), "%s", text);
    if(follow_tail) log->cursor = (uint8_t)(log->count - 1);
    return true;
}

// One vibro per arrival burst. Skips until the first history peek finishes.
static void buzz_incoming(LinkApp* app) {
    if(!app->notifications || !app->buzz_armed) return;
    uint32_t now = furi_get_tick();
    if(app->buzz_at && (now - app->buzz_at) < BUZZ_COOLDOWN_MS) return;
    app->buzz_at = now;
    notification_message(app->notifications, &sequence_msg_buzz);
}

static void arm_buzz(LinkApp* app) {
    app->buzz_armed = true;
}

static bool hist_add(LinkApp* app, uint8_t channel, uint32_t ts, const char* text) {
    if(channel >= CHAN_MAX || !text || !text[0]) return false;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    bool added = log_add(&app->log[channel], ts, text);
    furi_mutex_release(app->lock);
    paint(app);
    return added;
}

static bool dm_hist_add(LinkApp* app, const uint8_t pub[PUB_PREFIX_LEN], uint32_t ts, const char* text) {
    if(!text || !text[0]) return false;
    bool added = false;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    if(app->dm_mode && memcmp(app->dm_pub, pub, PUB_PREFIX_LEN) == 0) {
        added = log_add(&app->dm_log, ts, text);
    }
    furi_mutex_release(app->lock);
    paint(app);
    return added;
}

static void send_draft(LinkApp* app) {
    char text[TEXT_MAX + 1];
    uint8_t len;
    uint8_t channel;
    bool is_dm;
    uint8_t pub[PUB_PREFIX_LEN];
    furi_mutex_acquire(app->lock, FuriWaitForever);
    is_dm = app->send_is_dm && app->dm_mode;
    channel = app->open_idx;
    memcpy(pub, app->dm_pub, PUB_PREFIX_LEN);
    len = app->draft_len;
    memcpy(text, app->draft, len);
    text[len] = '\0';
    app->draft_len = 0;
    app->draft[0] = '\0';
    app->send_req = false;
    app->send_is_dm = false;
    furi_mutex_release(app->lock);
    if(len == 0) return;

    uint32_t timestamp = furi_hal_rtc_get_timestamp();
    char shown[TEXT_MAX + 1];
    shown[0] = '>';
    size_t copy = len;
    if(copy > TEXT_MAX - 1) copy = TEXT_MAX - 1;
    memcpy(shown + 1, text, copy);
    shown[copy + 1] = '\0';

    if(is_dm) {
        // CMD_SEND_TXT_MSG: type, attempt, timestamp, 6-byte pubkey prefix, text.
        uint8_t payload[8 + PUB_PREFIX_LEN + TEXT_MAX];
        payload[0] = CMD_SEND_TXT_MSG;
        payload[1] = 0;
        payload[2] = 0;
        memcpy(&payload[3], &timestamp, 4);
        memcpy(&payload[7], pub, PUB_PREFIX_LEN);
        memcpy(&payload[7 + PUB_PREFIX_LEN], text, len);
        link_set_state(app, StSend);
        send_frame(app, payload, (uint16_t)(7 + PUB_PREFIX_LEN + len));
        dm_hist_add(app, pub, timestamp, shown);
        return;
    }

    uint8_t payload[7 + TEXT_MAX];
    payload[0] = CMD_SEND_CHANNEL_TXT_MSG;
    payload[1] = 0;
    payload[2] = channel;
    memcpy(&payload[3], &timestamp, 4);
    memcpy(&payload[7], text, len);
    link_set_state(app, StSend);
    send_frame(app, payload, (uint16_t)(7 + len));
    hist_add(app, channel, timestamp, shown);
}

static void show_channel_message(LinkApp* app, uint8_t channel, uint32_t ts, const uint8_t* text, uint16_t len) {
    char body[TEXT_MAX + 1];
    copy_printable(body, sizeof(body), text, len);
    if(hist_add(app, channel, ts, body)) buzz_incoming(app);
}

static uint16_t channel_text_offset(const uint8_t* frame, uint16_t len) {
    if(frame[0] == PKT_CHANNEL_MSG3) return len > 11 ? 11 : len;
    return len > 8 ? 8 : len;
}

static uint32_t frame_timestamp(const uint8_t* frame, uint16_t len, uint16_t text_off) {
    if(text_off < 4 || text_off > len) return 0;
    uint32_t ts = 0;
    memcpy(&ts, frame + text_off - 4, 4);
    return ts;
}

static void on_self_info(LinkApp* app, const uint8_t* frame, uint16_t len) {
    char name[NAME_MAX + 1] = "node";
    if(len > 58) copy_printable(name, sizeof(name), frame + 58, (uint16_t)(len - 58));
    furi_mutex_acquire(app->lock, FuriWaitForever);
    snprintf(app->node_name, sizeof(app->node_name), "%s", name);
    snprintf(app->channel_name, sizeof(app->channel_name), "Public");
    app->connected = true;
    app->connect_paused = false;
    app->connect_tries = 0;
    app->host_batt_now = true;
    furi_mutex_release(app->lock);
    paint(app);
    send_get_channel(app, 0);
}

static void on_channel_info(LinkApp* app, const uint8_t* frame) {
    char name[SHOWN_NAME_LEN];
    copy_printable(name, sizeof(name), frame + 2, RADIO_NAME_LEN);
    store_channel(app, frame[1], name);
    scan_next_channel(app);
}

static void on_channel_text(LinkApp* app, const uint8_t* frame, uint16_t len) {
    bool version3 = frame[0] == PKT_CHANNEL_MSG3;
    uint8_t msg_ch = version3 ? (len > 4 ? frame[4] : 0) : (len > 1 ? frame[1] : 0);
    if(msg_ch >= CHAN_MAX) return;
    uint16_t text_at = channel_text_offset(frame, len);
    uint32_t ts = frame_timestamp(frame, len, text_at);
    show_channel_message(app, msg_ch, ts, frame + text_at, (uint16_t)(len - text_at));
}

static void on_contact_info(LinkApp* app, const uint8_t* frame, uint16_t len) {
    if(len < CONTACT_FRAME_MIN) return;
    // RESP_CODE_CONTACT: pubkey[32], type, flags, path_len, path[64], name[32], ...
    char name[SHOWN_NAME_LEN];
    copy_printable(name, sizeof(name), frame + 1 + 32 + 3 + 64, RADIO_NAME_LEN);
    if(!name[0]) return;

    furi_mutex_acquire(app->lock, FuriWaitForever);
    if(app->contact_count < CONTACT_MAX) {
        ContactSlot* slot = &app->contact[app->contact_count++];
        slot->filled = true;
        memcpy(slot->pub, frame + 1, PUB_PREFIX_LEN);
        snprintf(slot->name, sizeof(slot->name), "%s", name);
    }
    furi_mutex_release(app->lock);
}

static void on_contacts_done(LinkApp* app) {
    furi_mutex_acquire(app->lock, FuriWaitForever);
    app->contacts_ready = true;
    if(app->contact_count > 0 && app->contact_cursor >= app->contact_count) {
        app->contact_cursor = (uint8_t)(app->contact_count - 1);
    }
    furi_mutex_release(app->lock);
    link_set_state(app, StIdle);
    paint(app);
    send_peek(app);
}

static void on_contact_text(LinkApp* app, const uint8_t* frame, uint16_t len) {
    // Leave the radio queue alone. Only mirror into the open DM thread.
    bool version3 = frame[0] == PKT_CONTACT_MSG3;
    uint16_t pub_at = version3 ? 4 : 1;
    if(len < pub_at + PUB_PREFIX_LEN + 2 + 4) return;
    uint8_t pub[PUB_PREFIX_LEN];
    memcpy(pub, frame + pub_at, PUB_PREFIX_LEN);
    uint8_t txt_type = frame[pub_at + PUB_PREFIX_LEN + 1];
    uint16_t ts_at = (uint16_t)(pub_at + PUB_PREFIX_LEN + 2);
    uint16_t text_at = (uint16_t)(ts_at + 4);
    // Signed plain includes a 4-byte signature before the text.
    if(txt_type == 2) text_at = (uint16_t)(text_at + 4);
    if(text_at >= len) return;
    uint32_t ts = 0;
    memcpy(&ts, frame + ts_at, 4);
    char body[TEXT_MAX + 1];
    copy_printable(body, sizeof(body), frame + text_at, (uint16_t)(len - text_at));
    if(dm_hist_add(app, pub, ts, body)) buzz_incoming(app);
}

static void on_no_more(LinkApp* app) {
    if(app->state == StPeek) {
        furi_mutex_acquire(app->lock, FuriWaitForever);
        app->needs_radio = false;
        furi_mutex_release(app->lock);
        arm_buzz(app);
    }
    link_set_state(app, StIdle);
    paint(app);
    if(app->peek_again) send_peek(app);
}

static void on_saved_or_sent(LinkApp* app) {
    if(app->state == StAdd) {
        char name[RADIO_NAME_LEN];
        uint8_t idx;
        furi_mutex_acquire(app->lock, FuriWaitForever);
        idx = app->new_channel.slot;
        snprintf(name, sizeof(name), "%s", app->new_channel.name);
        app->list_cursor = idx;
        app->list_open = true;
        app->notice[0] = '\0';
        furi_mutex_release(app->lock);
        store_channel(app, idx, name);
    } else if(app->state == StSend) {
        furi_mutex_acquire(app->lock, FuriWaitForever);
        app->notice[0] = '\0';
        furi_mutex_release(app->lock);
        paint(app);
    }
    link_set_state(app, StIdle);
    if(app->peek_again) send_peek(app);
}

static void on_radio_error(LinkApp* app) {
    if(app->state == StAdd) {
        furi_mutex_acquire(app->lock, FuriWaitForever);
        snprintf(app->notice, sizeof(app->notice), "Not saved");
        furi_mutex_release(app->lock);
        link_set_state(app, StIdle);
        paint(app);
        return;
    }
    if(app->state == StSend) {
        furi_mutex_acquire(app->lock, FuriWaitForever);
        snprintf(app->notice, sizeof(app->notice), "Send failed");
        furi_mutex_release(app->lock);
        link_set_state(app, StIdle);
        paint(app);
        return;
    }
    if(app->state == StPeek) {
        furi_mutex_acquire(app->lock, FuriWaitForever);
        app->needs_radio = true;
        furi_mutex_release(app->lock);
        link_set_state(app, StIdle);
        paint(app);
        return;
    }
    if(app->state == StContacts) {
        furi_mutex_acquire(app->lock, FuriWaitForever);
        app->contacts_ready = true;
        furi_mutex_release(app->lock);
        link_set_state(app, StIdle);
        paint(app);
        send_peek(app);
        return;
    }
    if(app->state == StChannel) {
        store_channel(app, app->scan_idx, "");
        scan_next_channel(app);
        return;
    }
    link_set_state(app, StIdle);
}

// A missing reply must not leave the link busy. Peek timeouts are not treated as
// "radio needs update" — that flag is for an explicit unsupported-command error.
static void on_link_timeout(LinkApp* app) {
    if(app->state == StIdle) return;

    if(app->state == StPeek) {
        arm_buzz(app);
        link_set_state(app, StIdle);
        paint(app);
        if(app->peek_again) send_peek(app);
        return;
    }
    if(app->state == StConnect) {
        link_set_state(app, StIdle);
        return;
    }
    if(app->state == StSend || app->state == StAdd) {
        furi_mutex_acquire(app->lock, FuriWaitForever);
        snprintf(app->notice, sizeof(app->notice), "Timed out");
        furi_mutex_release(app->lock);
        link_set_state(app, StIdle);
        paint(app);
        return;
    }
    if(app->state == StContacts) {
        furi_mutex_acquire(app->lock, FuriWaitForever);
        app->contacts_ready = true;
        snprintf(app->notice, sizeof(app->notice), "Timed out");
        furi_mutex_release(app->lock);
        link_set_state(app, StIdle);
        paint(app);
        send_peek(app);
        return;
    }
    if(app->state == StChannel) {
        store_channel(app, app->scan_idx, "");
        scan_next_channel(app);
        return;
    }
    link_set_state(app, StIdle);
}

static void on_frame(LinkApp* app, const uint8_t* frame, uint16_t len) {
    uint8_t kind = frame[0];

    if(!app->connected && kind == PKT_SELF_INFO) {
        on_self_info(app, frame, len);
        return;
    }
    if(kind == PKT_MSG_WAITING) {
        // Radio push for any new queue traffic (channel or DM).
        buzz_incoming(app);
        app->peek_again = true;
        if(app->state == StIdle) send_peek(app);
        return;
    }
    if(kind == PKT_CHANNEL_INFO && len >= 34 && app->state == StChannel) {
        on_channel_info(app, frame);
        return;
    }
    if(kind == PKT_CONTACTS_START && app->state == StContacts) {
        link_bump_wait(app);
        return;
    }
    if(kind == PKT_CONTACT && app->state == StContacts) {
        link_bump_wait(app);
        on_contact_info(app, frame, len);
        return;
    }
    if(kind == PKT_END_CONTACTS && app->state == StContacts) {
        on_contacts_done(app);
        return;
    }
    if(kind == PKT_CONTACT_MSG || kind == PKT_CONTACT_MSG3) {
        if(app->state == StPeek) link_bump_wait(app);
        on_contact_text(app, frame, len);
        return;
    }
    if(kind == PKT_CHANNEL_MSG || kind == PKT_CHANNEL_MSG3) {
        if(app->state == StPeek) link_bump_wait(app);
        on_channel_text(app, frame, len);
        return;
    }
    if(kind == PKT_NO_MORE) {
        on_no_more(app);
        return;
    }
    // Channel send replies OK. Direct send replies SENT with an ack tag.
    if((kind == PKT_OK || kind == PKT_SENT) && (app->state == StSend || app->state == StAdd)) {
        on_saved_or_sent(app);
        return;
    }
    if(kind == PKT_ERR &&
       (app->state == StSend || app->state == StChannel || app->state == StPeek ||
        app->state == StAdd || app->state == StContacts)) {
        on_radio_error(app);
    }
}

static void take_byte(LinkApp* app, uint8_t byte) {
    app->rx_bytes++;
    switch(app->parse) {
    case WaitForMark:
        if(byte == '>') app->parse = WaitLenLow;
        break;
    case WaitLenLow:
        app->frame_len = byte;
        app->parse = WaitLenHigh;
        break;
    case WaitLenHigh:
        app->frame_len |= ((uint16_t)byte) << 8;
        app->frame_got = 0;
        if(app->frame_len == 0 || app->frame_len > FRAME_MAX) app->parse = WaitForMark;
        else app->parse = ReadBody;
        break;
    case ReadBody:
        if(app->frame_got < FRAME_MAX) app->frame[app->frame_got] = byte;
        app->frame_got++;
        if(app->frame_got >= app->frame_len) {
            on_frame(app, app->frame, app->frame_len);
            app->parse = WaitForMark;
        }
        break;
    }
}

static void send_set_channel(LinkApp* app) {
    char name[RADIO_NAME_LEN];
    uint8_t key[SECRET_LEN];
    uint8_t idx;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    idx = app->new_channel.slot;
    memcpy(name, app->new_channel.name, sizeof(name));
    memcpy(key, app->new_channel.key, sizeof(key));
    app->new_channel.save_pending = false;
    furi_mutex_release(app->lock);

    uint8_t payload[2 + RADIO_NAME_LEN + SECRET_LEN];
    memset(payload, 0, sizeof(payload));
    payload[0] = CMD_SET_CHANNEL;
    payload[1] = idx;
    size_t len = strlen(name);
    if(len > RADIO_NAME_LEN - 1) len = RADIO_NAME_LEN - 1;
    memcpy(&payload[2], name, len);
    memcpy(&payload[2 + RADIO_NAME_LEN], key, SECRET_LEN);
    link_set_state(app, StAdd);
    send_frame(app, payload, sizeof(payload));
}

static int32_t link_worker(void* ctx) {
    LinkApp* app = ctx;
    uint32_t next_try = furi_get_tick() + (app->otg_was_on ? 400 : 4000);
    uint32_t next_exp_guard = furi_get_tick();
    while(true) {
        uint32_t wait = 250;
        uint32_t now = furi_get_tick();
        if(!app->connected && !app->connect_paused && now < next_try) {
            uint32_t left = next_try - now;
            if(left < wait) wait = left;
        }
        if(app->wait_deadline && app->state != StIdle && now < app->wait_deadline) {
            uint32_t left = app->wait_deadline - now;
            if(left < wait) wait = left;
        }
        uint32_t events = furi_thread_flags_wait(EvStop | EvRx | EvUi, FuriFlagWaitAny, wait);
        if(events & FuriFlagError) {
            if(events == (uint32_t)FuriFlagErrorTimeout) events = 0;
            else break;
        }
        if(events & EvStop) break;

        // CardMount can re-arm expansion while we hold USART (firmware #4531).
        now = furi_get_tick();
        if((int32_t)(now - next_exp_guard) >= 0) {
            keep_expansion_off(app);
            next_exp_guard = now + 250;
        }

        uint8_t buf[64];
        size_t got;
        do {
            got = furi_stream_buffer_receive(app->rx_stream, buf, sizeof(buf), 0);
            for(size_t i = 0; i < got; i++) take_byte(app, buf[i]);
        } while(got > 0);

        now = furi_get_tick();
        if(app->wait_deadline && app->state != StIdle &&
           (int32_t)(now - app->wait_deadline) >= 0) {
            on_link_timeout(app);
        }

        bool save_pending = false;
        bool send_pending = false;
        bool contacts_pending = false;
        bool batt_now = false;
        bool kick = false;
        bool paused = false;
        bool linked = false;
        uint8_t tries = 0;
        furi_mutex_acquire(app->lock, FuriWaitForever);
        save_pending = app->new_channel.save_pending;
        send_pending = app->send_req;
        contacts_pending = app->contacts_req;
        batt_now = app->host_batt_now;
        kick = app->connect_kick;
        paused = app->connect_paused;
        linked = app->connected;
        tries = app->connect_tries;
        if(kick) {
            app->connect_kick = false;
            next_try = furi_get_tick();
        }
        furi_mutex_release(app->lock);
        // A peek or contacts reply owns the link until it finishes. The flags stay
        // set and the next idle pass writes the channel, DM, or message.
        if(app->state == StIdle) {
            if(save_pending) send_set_channel(app);
            else if(send_pending) send_draft(app);
            else if(contacts_pending) send_get_contacts(app);
        }

        now = furi_get_tick();
        // Host battery is fire-and-forget; send after connect and every ~20s.
        if(linked && app->serial &&
           (batt_now || (int32_t)(now - app->host_batt_next) >= 0)) {
            send_host_battery(app);
        }

        now = furi_get_tick();
        if(!linked && !paused && app->serial && (int32_t)(now - next_try) >= 0) {
            if(tries >= CONNECT_MAX_TRIES) {
                furi_mutex_acquire(app->lock, FuriWaitForever);
                app->connect_paused = true;
                furi_mutex_release(app->lock);
                link_set_state(app, StIdle);
                boot_log(app->storage, "connect_give_up");
                paint(app);
            } else {
                furi_mutex_acquire(app->lock, FuriWaitForever);
                app->connect_tries++;
                furi_mutex_release(app->lock);
                link_set_state(app, StConnect);
                send_app_start(app);
                next_try = now + CONNECT_RETRY_MS;
                paint(app);
            }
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
    app->notifications = furi_record_open(RECORD_NOTIFICATION);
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

    app->submenu = submenu_alloc();
    submenu_set_header(app->submenu, "Channel type");
    submenu_add_item(app->submenu, "Public", KindPublic, type_chosen, app);
    submenu_add_item(app->submenu, "Hashtag", KindHashtag, type_chosen, app);
    submenu_add_item(app->submenu, "Private", KindPrivate, type_chosen, app);
    view_set_previous_callback(submenu_get_view(app->submenu), type_back);
    view_dispatcher_add_view(app->view_dispatcher, ViewType, submenu_get_view(app->submenu));
    // Paint splash before the first frame so the empty title-rule never shows
    // during the 5V settle / UART acquire wait. Hold at least SPLASH_MIN_MS.
    splash_begin(app);
    view_dispatcher_switch_to_view(app->view_dispatcher, ViewChat);

    // Battery-only OTG inrush can remount the SD card. That reloads expansion
    // settings and re-arms USART detection (flipperzero-firmware#4531). If we
    // already hold USART, the expansion worker furi_checks on a failed acquire.
    // Order: disable → enable 5V → settle → disable again → then claim USART.
    // boot.log on the SD card records each step for offline crash diagnosis.
    app->expansion = furi_record_open(RECORD_EXPANSION);
    app->storage = furi_record_open(RECORD_STORAGE);
    Power* power = furi_record_open(RECORD_POWER);

    boot_log_reset(app->storage);
    boot_log(app->storage, "expansion_disable");
    keep_expansion_off(app);

    app->otg_was_on = gpio_5v_present();
    boot_log(app->storage, app->otg_was_on ? "5v_already_on" : "otg_enable");
    if(!ensure_gpio_5v(power)) {
        boot_log(app->storage, "otg_fail");
        splash_hold_remaining(app);
        set_lines(app, "Meshcore Zero", "No GPIO 5V power", "Enable 5V or USB", "");
    } else {
        boot_log(app->storage, "otg_ok_settle");
        furi_delay_ms(app->otg_was_on ? OTG_SETTLE_ALREADY_MS : OTG_SETTLE_MS);

        for(uint8_t i = 0; i < UART_ACQUIRE_TRIES; i++) {
            boot_log(app->storage, "expansion_disable_again");
            keep_expansion_off(app);
            boot_log(app->storage, "uart_acquire");
            app->serial = furi_hal_serial_control_acquire(FuriHalSerialIdUsart);
            if(app->serial) break;
            furi_delay_ms(UART_ACQUIRE_GAP_MS);
        }

        if(!app->serial) {
            boot_log(app->storage, "uart_busy");
            splash_hold_remaining(app);
            set_lines(app, "Meshcore Zero", "Serial is busy", "Back to exit", "");
        } else {
            boot_log(app->storage, "uart_init");
            furi_hal_serial_init(app->serial, BAUD_RATE);
            furi_hal_serial_async_rx_start(app->serial, on_serial_rx, app, false);
            boot_log(app->storage, "uart_ready");

            app->worker = furi_thread_alloc_ex("MeshcoreZero", 3072, link_worker, app);
            furi_thread_start(app->worker);
            // Finish the splash hold on the main thread, then one clean connect frame.
            splash_hold_remaining(app);
            paint(app);
        }
    }
    view_dispatcher_run(app->view_dispatcher);

    // Stop the worker before releasing UART so it cannot TX on a freed handle.
    if(app->worker) {
        furi_thread_flags_set(furi_thread_get_id(app->worker), EvStop);
        furi_thread_join(app->worker);
        furi_thread_free(app->worker);
        app->worker = NULL;
    }
    if(app->serial) {
        furi_hal_serial_async_rx_stop(app->serial);
        furi_hal_serial_deinit(app->serial);
        furi_hal_serial_control_release(app->serial);
        app->serial = NULL;
    }
    // Leave OTG requested so the radio stays powered for the phone.
    boot_log(app->storage, "exit");
    expansion_enable(app->expansion);
    furi_record_close(RECORD_POWER);
    furi_record_close(RECORD_STORAGE);
    furi_record_close(RECORD_EXPANSION);
    app->storage = NULL;
    app->expansion = NULL;

    view_dispatcher_remove_view(app->view_dispatcher, ViewType);
    view_dispatcher_remove_view(app->view_dispatcher, ViewKeyboard);
    view_dispatcher_remove_view(app->view_dispatcher, ViewChat);
    submenu_free(app->submenu);
    text_input_free(app->text_input);
    view_free(app->view);
    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);
    app->notifications = NULL;
    furi_stream_buffer_free(app->rx_stream);
    furi_mutex_free(app->lock);
    free(app);
    return 0;
}
