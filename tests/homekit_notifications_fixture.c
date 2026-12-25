/* Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
 * The runner inserts production notification functions below.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <json_generator.h>
#include <cJSON.h>

#define HAP_SUCCESS 0
#define HAP_FAIL (-1)
#define HAP_INTERNAL_EVENT_TRIGGER_NOTIF 1
#define HAP_MAX_SESSIONS 2
#define STATE_VERIFIED 1
#define STATE_INVALID 0
#define ESP_MFI_DEBUG(...) ((void)0)
#define ESP_LOGD(...) ((void)0)
#define HAP_CHAR_PERM_PR (1 << 0)
#define HAP_CHAR_PERM_EV (1 << 2)
#define HAP_CHAR_PERM_SPECIAL_READ (1 << 6)
#define hap_platform_memory_free free
#define set_bit(val, index) ((val) |= (1 << index))
typedef enum {
    HAP_CHAR_FORMAT_BOOL, HAP_CHAR_FORMAT_UINT8, HAP_CHAR_FORMAT_UINT16,
    HAP_CHAR_FORMAT_UINT32, HAP_CHAR_FORMAT_INT, HAP_CHAR_FORMAT_FLOAT,
    HAP_CHAR_FORMAT_STRING, HAP_CHAR_FORMAT_DATA, HAP_CHAR_FORMAT_TLV8
} hap_char_format_t;
typedef union {
    bool b; int i; float f; char *s;
    struct { uint8_t *buf; uint32_t buflen; } d;
} hap_val_t;
typedef struct hap_acc { int aid; struct hap_serv *first; struct hap_acc *next; } __hap_acc_t;
typedef __hap_acc_t hap_acc_t;
typedef struct hap_serv { __hap_acc_t *parent; struct hap_char *first; struct hap_serv *next; } hap_serv_t;
typedef struct hap_char {
    int iid;
    uint16_t permission;
    hap_char_format_t format;
    hap_val_t val;
    uint16_t ev_ctrls, owner_ctrl, pending_ctrls;
    bool update_called;
    hap_serv_t *parent;
    struct hap_char *next;
} __hap_char_t;
typedef __hap_char_t hap_char_t;
typedef struct { int state, conn_identifier; } hap_secure_session_t;
static struct {
    int server;
    hap_secure_session_t *sessions[HAP_MAX_SESSIONS];
    bool disconnected_event_sent;
} hap_priv;
static bool loop_started, event_queue_full;
static unsigned events, announcements, closes[HAP_MAX_SESSIONS], lru[HAP_MAX_SESSIONS];
static struct { char bytes[131072]; size_t size, limit, fail_after; int failure; unsigned calls; } sockets[HAP_MAX_SESSIONS];
/* The television, its speaker and the battery, then a service for each input. */
enum { INPUTS = 16, PER_INPUT = 5, OTHERS = 3, CHARACTERISTICS = OTHERS * PER_INPUT + INPUTS * PER_INPUT };
static __hap_acc_t accessories[2];
static hap_serv_t services[OTHERS + INPUTS + 1];
static hap_secure_session_t sessions[HAP_MAX_SESSIONS];
static hap_char_t characteristics[CHARACTERISTICS];

static bool is_hap_loop_started(void) { return loop_started; }
static int hap_send_event(int event) {
    assert(event == HAP_INTERNAL_EVENT_TRIGGER_NOTIF);
    if (event_queue_full) return HAP_FAIL;
    ++events; return HAP_SUCCESS;
}
static hap_acc_t *hap_get_first_acc(void) { return &accessories[0]; }
static hap_acc_t *hap_acc_get_next(hap_acc_t *ha) { return ha->next; }
static hap_serv_t *hap_acc_get_first_serv(hap_acc_t *ha) { return ha->first; }
static hap_serv_t *hap_serv_get_next(hap_serv_t *hs) { return hs ? hs->next : NULL; }
static __hap_acc_t *hap_serv_get_parent(hap_serv_t *hs) { return hs->parent; }
static hap_char_t *hap_serv_get_first_char(hap_serv_t *hs) { return hs->first; }
static hap_char_t *hap_char_get_next(hap_char_t *hc) { return hc->next; }
static hap_serv_t *hap_char_get_parent(hap_char_t *hc) { return hc->parent; }
static int hap_char_check_val_constraints(hap_char_t *hc, hap_val_t *val) { (void)hc; (void)val; return HAP_SUCCESS; }
/* As the transport does, a failed send closes the session; homekit_connections_test.cpp checks that one. */
static int hap_httpd_send(int server, int fd, const char *bytes, size_t size, int flags) {
    assert(!server && fd >= 0 && fd < HAP_MAX_SESSIONS && !flags && sessions[fd].state == STATE_VERIFIED);
    ++sockets[fd].calls;
    if (sockets[fd].size >= sockets[fd].fail_after) {
        sessions[fd].state = STATE_INVALID; ++closes[fd];
        return sockets[fd].failure;
    }
    if (size > sockets[fd].fail_after - sockets[fd].size) size = sockets[fd].fail_after - sockets[fd].size;
    if (size > sockets[fd].limit) size = sockets[fd].limit;
    assert(size && sockets[fd].size + size < sizeof(sockets[fd].bytes));
    memcpy(sockets[fd].bytes + sockets[fd].size, bytes, size);
    sockets[fd].size += size;
    return size;
}
static void httpd_sess_update_lru_counter(int server, int fd) { assert(!server); ++lru[fd]; }
static void hap_mdns_announce(bool value) { assert(!value); ++announcements; }
static int esp_mfi_base64_encode(char *data, int size, char *out, int capacity, int *length) {
    (void)data; (void)size; (void)out; (void)capacity; (void)length;
    assert(!"Data format is not used by these fixtures"); return -1;
}

/* INSERT PRODUCTION FUNCTIONS */

static void reset(void) {
    memset(&hap_priv, 0, sizeof(hap_priv));
    memset(accessories, 0, sizeof(accessories)); memset(services, 0, sizeof(services));
    memset(characteristics, 0, sizeof(characteristics));
    memset(sockets, 0, sizeof(sockets));
    memset(closes, 0, sizeof(closes)); memset(lru, 0, sizeof(lru));
    events = announcements = 0; loop_started = true; event_queue_full = false;
    for (int i = 0; i < HAP_MAX_SESSIONS; ++i) {
        sessions[i] = (hap_secure_session_t){.state = STATE_VERIFIED, .conn_identifier = i};
        hap_priv.sessions[i] = &sessions[i];
        sockets[i].limit = SIZE_MAX; sockets[i].fail_after = SIZE_MAX; sockets[i].failure = -1;
    }
    /* The first service and the second accessory have nothing in them. */
    accessories[0] = (hap_acc_t){.aid = 1, .first = &services[0], .next = &accessories[1]};
    accessories[1] = (hap_acc_t){.aid = 2};
    services[0] = (hap_serv_t){.parent = &accessories[0], .next = &services[1]};
    for (int i = 0; i < CHARACTERISTICS; ++i) {
        const int s = 1 + i / PER_INPUT;
        const bool last = i % PER_INPUT == PER_INPUT - 1;
        services[s].parent = &accessories[0];
        if (i % PER_INPUT == 0) services[s].first = &characteristics[i];
        if (s < OTHERS + INPUTS) services[s].next = &services[s + 1];
        characteristics[i] = (hap_char_t){
            .iid = i + 1, .permission = HAP_CHAR_PERM_PR | HAP_CHAR_PERM_EV, .format = HAP_CHAR_FORMAT_INT, .val.i = i,
            .ev_ctrls = 3, .parent = &services[s], .next = last ? NULL : &characteristics[i + 1],
        };
    }
}

static void update(hap_char_t *hc, int value) {
    hap_val_t val = {.i = value};
    assert(hap_char_update_val(hc, &val) == HAP_SUCCESS);
}
static void update_name(hap_char_t *hc, char *name) {
    hap_val_t val = {.s = name};
    assert(hap_char_update_val(hc, &val) == HAP_SUCCESS);
}
static void clear_sockets(void) { for (int i = 0; i < HAP_MAX_SESSIONS; ++i) sockets[i].size = 0; }
static bool nothing_pending(void) {
    for (int i = 0; i < CHARACTERISTICS; ++i) if (characteristics[i].pending_ctrls || characteristics[i].owner_ctrl) return false;
    return !hap_get_pending_notif_char(NULL);
}

static unsigned verify_events(int fd, hap_char_t **expected, size_t count) {
    const char *input = sockets[fd].bytes;
    const char *end = input + sockets[fd].size;
    size_t seen = 0; unsigned messages = 0;
    while (input < end) {
        assert(strncmp(input, "EVENT/1.0 200 OK\r\n", 18) == 0);
        const char *content = strstr(input, "Content-Length: ");
        const char *body = strstr(input, "\r\n\r\n");
        assert(content && body && content < body);
        size_t length = strtoul(content + strlen("Content-Length: "), NULL, 10); body += 4;
        assert(length && length <= (size_t)(end - body));
        const char *parse_end = NULL;
        cJSON *root = cJSON_ParseWithLengthOpts(body, length, &parse_end, false);
        assert(root && parse_end == body + length);
        cJSON *array = cJSON_GetObjectItemCaseSensitive(root, "characteristics");
        assert(cJSON_IsArray(array) && cJSON_GetArraySize(array) > 0);
        for (cJSON *item = array->child; item; item = item->next) {
            assert(seen < count);
            hap_char_t *hc = expected[seen++];
            assert(cJSON_GetObjectItemCaseSensitive(item, "aid")->valueint == 1);
            assert(cJSON_GetObjectItemCaseSensitive(item, "iid")->valueint == hc->iid);
            cJSON *value = cJSON_GetObjectItemCaseSensitive(item, "value");
            if (hc->format == HAP_CHAR_FORMAT_STRING) assert(cJSON_IsString(value) && strcmp(value->valuestring, hc->val.s) == 0);
            else assert(cJSON_IsNumber(value) && value->valueint == hc->val.i);
        }
        cJSON_Delete(root); ++messages; input = body + length;
    }
    assert(seen == count && input == end);
    return messages;
}

/* One save can replace every activity. Every input's name, label and state then
 * change before anything is sent, with the television, speaker and battery. */
static void replace_everything_test(void) {
    reset();
    hap_char_t *expected[CHARACTERISTICS]; size_t count = 0;
    char names[INPUTS][64];
    for (int i = OTHERS * PER_INPUT; i < CHARACTERISTICS; i += PER_INPUT) {
        hap_char_t *name = &characteristics[i], *label = &characteristics[i + 1];
        name->format = label->format = HAP_CHAR_FORMAT_STRING;
        name->val.s = strdup("Deleted"); label->val.s = strdup("Deleted");
        label->permission = HAP_CHAR_PERM_PR; label->ev_ctrls = 0;
    }
    /* The first pass frees every input; the second gives it a new activity. */
    for (int pass = 0; pass < 2; ++pass) for (int i = 0; i < CHARACTERISTICS; ++i) {
        const int input = i / PER_INPUT - OTHERS, field = i % PER_INPUT;
        if (input >= 0 && field < 2) {
            if (pass) { memset(names[input], 'a' + input, 63); names[input][63] = '\0'; }
            else snprintf(names[input], sizeof(names[input]), "Unused %d", input + 1);
            update_name(&characteristics[i], names[input]);
        } else update(&characteristics[i], 1000 * (pass + 1) + i);
    }
    for (int i = 0; i < CHARACTERISTICS; ++i) if (characteristics[i].permission & HAP_CHAR_PERM_EV) expected[count++] = &characteristics[i];
    assert(count == CHARACTERISTICS - INPUTS);
    assert(events);
    hap_send_notification_unlocked(NULL);
    verify_events(0, expected, count); verify_events(1, expected, count);
    assert(nothing_pending());
    clear_sockets(); hap_send_notification_unlocked(NULL);
    assert(!sockets[0].size && !sockets[1].size);
    for (int i = 0; i < CHARACTERISTICS; ++i) if (characteristics[i].format == HAP_CHAR_FORMAT_STRING) free(characteristics[i].val.s);
}

/* A controller is not told of its own change, but of every later one. */
static void own_changes_test(void) {
    hap_char_t *hc = &characteristics[20], *expected[] = {hc};
    reset(); hap_char_set_owner_ctrl(hc, 0); update(hc, 1);
    hap_send_notification_unlocked(NULL);
    assert(!sockets[0].size && nothing_pending()); verify_events(1, expected, 1);
    /* Amity changes the value again before the first change is sent. */
    reset(); hap_char_set_owner_ctrl(hc, 0); update(hc, 1); update(hc, 2);
    hap_send_notification_unlocked(NULL);
    verify_events(0, expected, 1); verify_events(1, expected, 1);
    /* The other controller changes it again. */
    reset(); hap_char_set_owner_ctrl(hc, 0); update(hc, 1); hap_char_set_owner_ctrl(hc, 1); update(hc, 2);
    hap_send_notification_unlocked(NULL);
    verify_events(0, expected, 1); assert(!sockets[1].size);
    /* An update to the same value neither sends nor hides anything. */
    reset(); hap_char_set_owner_ctrl(hc, 0); update(hc, hc->val.i);
    assert(!events && nothing_pending());
    hap_char_set_owner_ctrl(hc, 0); update(hc, 1); update(hc, 1);
    hap_send_notification_unlocked(NULL);
    assert(!sockets[0].size); verify_events(1, expected, 1);
    /* Nor does a change that controllers cannot ask to be told of. */
    reset(); hc->permission = HAP_CHAR_PERM_PR; hc->ev_ctrls = 0; update(hc, 1);
    assert(!events && hc->val.i == 1 && nothing_pending());
}

/* A change whose event did not fit in the SDK's event queue goes with the next. */
static void lost_event_test(void) {
    reset();
    hap_char_t *expected[] = {&characteristics[3], &characteristics[40]};
    event_queue_full = true; update(expected[1], 1); assert(!events);
    event_queue_full = false; update(expected[0], 2); assert(events == 1);
    hap_send_notification_unlocked(NULL);
    verify_events(0, expected, 2); verify_events(1, expected, 2);
    /* Values set before HomeKit starts are not changes to report. */
    reset(); loop_started = false; update(expected[0], 5);
    assert(!events && expected[0]->val.i == 5 && nothing_pending());
}

static void long_names_test(void) {
    reset();
    char names[16][64]; hap_char_t *expected[16];
    for (int i = 0; i < 16; ++i) {
        memset(names[i], 'a' + i, 63); names[i][63] = '\0';
        characteristics[i].format = HAP_CHAR_FORMAT_STRING; characteristics[i].val.s = names[i];
        expected[i] = &characteristics[i]; assert(hap_queue_event(expected[i]) == HAP_SUCCESS);
    }
    sockets[0].limit = 7; sockets[1].limit = 31; /* Positive short writes. */
    hap_send_notification_unlocked(NULL);
    assert(nothing_pending() && !closes[0] && !closes[1] && lru[0] == 1 && lru[1] == 1);
    assert(verify_events(0, expected, 16) >= 2 && verify_events(1, expected, 16) >= 2);
}

static void subscriptions_and_failures_test(void) {
    reset();
    characteristics[0].owner_ctrl = 1; characteristics[1].ev_ctrls = 2;
    hap_char_t *expected[16];
    for (int i = 0; i < 16; ++i) { expected[i] = &characteristics[i]; assert(hap_queue_event(expected[i]) == HAP_SUCCESS); }
    hap_send_notification_unlocked(NULL);
    verify_events(0, expected + 2, 14); verify_events(1, expected, 16);
    assert(nothing_pending());
    for (int failure = -1; failure <= 0; ++failure) {
        reset(); sockets[0].fail_after = 115; sockets[0].failure = failure;
        for (int i = 0; i < 16; ++i) { expected[i] = &characteristics[i]; assert(hap_queue_event(expected[i]) == HAP_SUCCESS); }
        hap_send_notification_unlocked(NULL);
        assert(closes[0] == 1 && sessions[0].state == STATE_INVALID && !lru[0] && !closes[1]);
        verify_events(1, expected, 16);
    }
}

static void oversized_and_boundary_test(void) {
    char value[4097];
    for (int i = 0; i < 4096; ++i) value[i] = i % 4 == 0 ? '"' : i % 4 == 1 ? '\\' : i % 4 == 2 ? '\n' : 'x';
    value[4096] = '\0';
    reset(); characteristics[0].format = HAP_CHAR_FORMAT_STRING; characteristics[0].val.s = value;
    hap_char_t *expected[] = {&characteristics[0], &characteristics[1]};
    sockets[0].limit = 11;
    assert(hap_queue_event(expected[0]) == HAP_SUCCESS && hap_queue_event(expected[1]) == HAP_SUCCESS);
    hap_send_notification_unlocked(NULL);
    assert(verify_events(0, expected, 2) == 2 && verify_events(1, expected, 2) == 2);
    /* Fill every edge around the fixed buffer's final comma/closing bytes. */
    for (size_t size = 900; size < 1025; ++size) {
        reset(); memset(value, 'x', size); value[size] = '\0';
        characteristics[0].format = HAP_CHAR_FORMAT_STRING; characteristics[0].val.s = value;
        assert(hap_queue_event(expected[0]) == HAP_SUCCESS && hap_queue_event(expected[1]) == HAP_SUCCESS);
        hap_send_notification_unlocked(NULL); verify_events(0, expected, 2); verify_events(1, expected, 2);
    }
}

static void disconnected_test(void) {
    reset(); hap_priv.sessions[0] = hap_priv.sessions[1] = NULL;
    assert(hap_queue_event(&characteristics[0]) == HAP_SUCCESS); hap_send_notification_unlocked(NULL);
    assert(announcements == 1 && hap_priv.disconnected_event_sent);
    assert(hap_queue_event(&characteristics[0]) == HAP_SUCCESS); hap_send_notification_unlocked(NULL);
    assert(announcements == 1);
}

int main(void) {
    replace_everything_test(); own_changes_test(); lost_event_test(); long_names_test();
    subscriptions_and_failures_test(); oversized_and_boundary_test(); disconnected_test();
    puts("HomeKit notifications: a full replacement, own and lost changes, long/escaped JSON batches, oversized streaming, subscriptions and short/failed writes passed");
    return 0;
}
