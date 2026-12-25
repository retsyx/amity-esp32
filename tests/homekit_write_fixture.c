/* Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
 * The Python runner inserts the production write handler and JSON writer below.
 * Requests are parsed, and responses written, by the managed JSON components.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cJSON.h>
#include <json_generator.h>
#include <json_parser.h>
#include <esp_hap_acc.h>
#include <esp_hap_char.h>
#include <esp_hap_pair_common.h>
#include <esp_hap_serv.h>

#define ESP_MFI_DEBUG(...) ((void)0)

typedef struct { hap_secure_session_t *session; } httpd_req_t;

static __hap_acc_t accessory;
/* Three services share the application's callback. The last has one of its own. */
enum { TELEVISION, INPUT, NEXT_INPUT, OTHER, SERVICES };
enum { POWER = 1, TV_NAME, NAME, VISIBLE, NEXT_NAME, NEXT_VISIBLE, DATA, READ_ONLY, OTHER_NAME, CHARACTERISTICS };
static __hap_serv_t services[SERVICES];
static __hap_char_t characteristics[CHARACTERISTICS];

static char response[4096];
static size_t response_size;
static struct { int iid, number; char text[256]; } written[16];
static int writes, calls, failing_iid;

static void *hap_platform_memory_calloc(size_t count, size_t size) { return calloc(count, size); }
static void hap_platform_memory_free(void *memory) { free(memory); }
static void *hap_platform_httpd_get_sess_ctx(httpd_req_t *req) { return req->session; }
static int64_t esp_timer_get_time(void) { return 1000000; }
int hap_get_ctrl_session_index(hap_secure_session_t *session) { assert(session); return 0; }
void hap_char_manage_notification(hap_char_t *hc, int index, bool enabled) { assert(hc && !index); (void)enabled; }
void hap_char_set_owner_ctrl(hap_char_t *hc, int index) { assert(hc && !index); }
hap_serv_t *hap_char_get_parent(hap_char_t *hc) { return ((__hap_char_t *)hc)->parent; }
hap_acc_t *hap_serv_get_parent(hap_serv_t *hs) { return ((__hap_serv_t *)hs)->parent; }
hap_acc_t *hap_acc_get_by_aid(int32_t aid) { return aid == accessory.aid ? (hap_acc_t *)&accessory : NULL; }
hap_char_t *hap_acc_get_char_by_iid(hap_acc_t *ha, int32_t iid) {
    return ha && iid > 0 && iid < CHARACTERISTICS ? (hap_char_t *)&characteristics[iid] : NULL;
}
static void hap_http_json_flush_chunk(char *data, void *context) {
    (void)context;
    const size_t size = strlen(data);
    assert(response_size + size < sizeof(response));
    memcpy(response + response_size, data, size + 1);
    response_size += size;
}
/* Base64 data stands for itself here. Only the request's escapes matter. */
static int esp_mfi_base64_encode(const char *data, int size, char *out, int capacity, int *length) {
    assert(size < capacity);
    memcpy(out, data, size);
    *length = size;
    return 0;
}
static int esp_mfi_base64_decode(const char *data, int size, char *out, int capacity, int *length) {
    assert(size < capacity && data == out);
    *length = size;
    return 0;
}

/* INSERT PRODUCTION FUNCTIONS */

static int write_callback(hap_write_data_t data[], int count, void *serv_priv, void *session) {
    assert(session && serv_priv == ((__hap_serv_t *)hap_char_get_parent(data[0].hc))->priv);
    ++calls;
    int result = HAP_SUCCESS;
    for (int i = 0; i < count; ++i) {
        const __hap_char_t *hc = (const __hap_char_t *)data[i].hc;
        assert(writes < (int)(sizeof(written) / sizeof(written[0])));
        written[writes].iid = hc->iid;
        if (hc->format == HAP_CHAR_FORMAT_STRING) {
            assert(strlen(data[i].val.s) < sizeof(written[0].text));
            strcpy(written[writes].text, data[i].val.s);
        } else if (hc->format == HAP_CHAR_FORMAT_DATA) {
            memcpy(written[writes].text, data[i].val.d.buf, data[i].val.d.buflen);
        } else written[writes].number = data[i].val.i;
        ++writes;
        *data[i].status = hc->iid == failing_iid ? HAP_STATUS_COMM_ERR : HAP_STATUS_SUCCESS;
        if (hc->iid == failing_iid) result = HAP_FAIL;
    }
    return result;
}
static int other_callback(hap_write_data_t data[], int count, void *serv_priv, void *session) {
    assert(count == 1 && data[0].hc == (hap_char_t *)&characteristics[OTHER_NAME]);
    return write_callback(data, count, serv_priv, session);
}

static void reset(void) {
    memset(services, 0, sizeof(services));
    memset(characteristics, 0, sizeof(characteristics));
    accessory.aid = 1;
    for (int i = 0; i < SERVICES; ++i) {
        services[i].parent = (hap_acc_t *)&accessory;
        services[i].write_cb = i == OTHER ? other_callback : write_callback;
    }
    const struct { int iid, service; hap_char_format_t format; } each[] = {
        {POWER, TELEVISION, HAP_CHAR_FORMAT_UINT8}, {TV_NAME, TELEVISION, HAP_CHAR_FORMAT_STRING},
        {NAME, INPUT, HAP_CHAR_FORMAT_STRING}, {VISIBLE, INPUT, HAP_CHAR_FORMAT_UINT8},
        {NEXT_NAME, NEXT_INPUT, HAP_CHAR_FORMAT_STRING}, {NEXT_VISIBLE, NEXT_INPUT, HAP_CHAR_FORMAT_UINT8},
        {DATA, TELEVISION, HAP_CHAR_FORMAT_DATA}, {READ_ONLY, TELEVISION, HAP_CHAR_FORMAT_STRING},
        {OTHER_NAME, OTHER, HAP_CHAR_FORMAT_STRING},
    };
    for (size_t i = 0; i < sizeof(each) / sizeof(each[0]); ++i) {
        __hap_char_t *hc = &characteristics[each[i].iid];
        hc->iid = each[i].iid;
        hc->format = each[i].format;
        hc->permission = each[i].iid == READ_ONLY ? HAP_CHAR_PERM_PR : HAP_CHAR_PERM_PR | HAP_CHAR_PERM_PW;
        hc->parent = (hap_serv_t *)&services[each[i].service];
    }
    writes = calls = failing_iid = 0;
    memset(written, 0, sizeof(written));
    response_size = 0;
    response[0] = '\0';
}

/* Handles one PUT /characteristics body and returns whether every write succeeded. */
static bool put(const char *body) {
    hap_secure_session_t session = {0};
    httpd_req_t req = {&session};
    jparse_ctx_t context;
    char buffer[64] = {0};
    if (json_parse_start(&context, body, strlen(body)) != HAP_SUCCESS) {
        fprintf(stderr, "%s was not parsed\n", body);
        abort();
    }
    const int result = hap_http_handle_set_char(&context, buffer, sizeof(buffer), &req);
    json_parse_end(&context);
    return result == HAP_SUCCESS;
}
static bool put_value(int iid, const char *value) {
    char body[1024];
    snprintf(body, sizeof(body), "{\"characteristics\":[{\"aid\":1,\"iid\":%d,\"value\":%s}]}", iid, value);
    return put(body);
}
/* The statuses the response reports, in its order. */
static void check_statuses(const int (*expected)[2], int count) {
    cJSON *root = cJSON_Parse(response);
    const cJSON *array = cJSON_GetObjectItemCaseSensitive(root, "characteristics");
    assert(cJSON_IsArray(array) && cJSON_GetArraySize(array) == count);
    for (int i = 0; i < count; ++i) {
        const cJSON *item = cJSON_GetArrayItem(array, i);
        assert(cJSON_GetObjectItemCaseSensitive(item, "iid")->valueint == expected[i][0]);
        assert(cJSON_GetObjectItemCaseSensitive(item, "status")->valueint == expected[i][1]);
    }
    cJSON_Delete(root);
}

/* What a controller reads after the text was written. */
static void check_read_back(const char *text) {
    char buffer[32] = {0};
    json_gen_str_t json;
    hap_val_t value = {.s = (char *)text};
    response_size = 0;
    json_gen_str_start(&json, buffer, sizeof(buffer), hap_http_json_flush_chunk, NULL);
    json_gen_start_object(&json);
    hap_add_char_val_json(HAP_CHAR_FORMAT_STRING, "value", &value, &json);
    json_gen_end_object(&json);
    json_gen_str_end(&json);
    cJSON *root = cJSON_Parse(response);
    assert(root && strcmp(cJSON_GetObjectItemCaseSensitive(root, "value")->valuestring, text) == 0);
    cJSON_Delete(root);
}

/* The application gets the text a controller meant, not its JSON spelling. */
static void string_values_test(void) {
    char longest[64], quotes[127];
    memset(longest, '"', 63); longest[63] = '\0';
    for (int i = 0; i < 63; ++i) memcpy(quotes + 2 * i, "\\\"", 2);
    quotes[126] = '\0';
    const struct { const char *sent, *text; } values[] = {
        {"Couch", "Couch"}, {"", ""}, {"Kid \\\"A\\\"", "Kid \"A\""}, {"TV\\/PC", "TV/PC"}, {"TV/PC", "TV/PC"},
        {"C:\\\\TV", "C:\\TV"}, {"\\\\\\\"", "\\\""}, {"\\\\u0041", "\\u0041"}, {"\\\\u0000", "\\u0000"},
        {"\\b\\f\\n\\r\\t", "\b\f\n\r\t"}, {"\\u0001\\u001F", "\x01\x1f"}, {"\\u0041", "A"},
        {"caf\\u00e9", "caf\xc3\xa9"}, {"caf\xc3\xa9", "caf\xc3\xa9"}, {"\\u2019\\uFFFD", "\xe2\x80\x99\xef\xbf\xbd"},
        {"\\ud83d\\uDCFA TV", "\xf0\x9f\x93\xba TV"}, {"\xf0\x9f\x93\xba", "\xf0\x9f\x93\xba"},
        {quotes, longest},
    };
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        char value[256];
        snprintf(value, sizeof(value), "\"%s\"", values[i].sent);
        for (int iid = TV_NAME; iid <= NAME; ++iid) {
            reset();
            assert(put_value(iid, value) && !response_size);
            assert(calls == 1 && writes == 1 && written[0].iid == iid);
            if (strcmp(written[0].text, values[i].text)) {
                fprintf(stderr, "%s was passed on as %s\n", value, written[0].text);
                abort();
            }
        }
        check_read_back(values[i].text);
    }
}

/* Text without a UTF-8 form, and a NUL, which would end the name, are refused. */
static void refused_strings_test(void) {
    const char *values[] = {
        "\"\\u0000\"", "\"TV\\u0000PC\"", "\"\\\\\\u0000\"", "\"\\ud83d\"", "\"\\ud83d TV\"", "\"\\udcfa\"",
        "\"\\ud83d\\ud83d\"", "\"\\udcfa\\ud83d\"", "\"\\ud83d\\\\udcfa\"", "1", "true", "null", "{}", "[]",
    };
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        reset();
        if (put_value(NAME, values[i]) || calls) {
            fprintf(stderr, "%s was accepted\n", values[i]);
            abort();
        }
        check_statuses((const int[][2]){{NAME, HAP_STATUS_VAL_INVALID}}, 1);
    }
    /* The parser refuses the whole request for an escape that JSON has not. */
    for (const char **body = (const char *[]){"{\"value\":\"\\x\"}", "{\"value\":\"\\u12g4\"}", "{\"value\":\"\\u12\"}", NULL}; *body; ++body) {
        jparse_ctx_t context;
        assert(json_parse_start(&context, *body, strlen(*body)) != HAP_SUCCESS);
    }
}

/* Data and TLV8 values keep their own handling of an escaped slash. */
static void data_test(void) {
    reset();
    assert(put_value(DATA, "\"AB\\/+\"") && calls == 1 && strcmp(written[0].text, "AB/+") == 0);
}

/* Services with the same callback get one call with all their values, in the
 * order of the request, so that the application can apply them together. */
static void one_call_test(void) {
    reset();
    assert(put("{\"characteristics\":[{\"aid\":1,\"iid\":3,\"value\":\"Den\"},{\"aid\":1,\"iid\":6,\"value\":1},"
               "{\"aid\":1,\"iid\":1,\"value\":1},{\"aid\":1,\"iid\":4,\"value\":0}]}") && !response_size);
    assert(calls == 1 && writes == 4);
    assert(written[0].iid == NAME && !strcmp(written[0].text, "Den") && written[1].iid == NEXT_VISIBLE);
    assert(written[2].iid == POWER && written[3].iid == VISIBLE && written[1].number == 1 && written[3].number == 0);
    /* A service with a callback or private data of its own gets its own call. */
    for (int own_data = 0; own_data < 2; ++own_data) {
        reset();
        if (own_data) {
            services[OTHER].write_cb = write_callback;
            services[OTHER].priv = &accessory;
        }
        assert(put("{\"characteristics\":[{\"aid\":1,\"iid\":3,\"value\":\"Den\"},{\"aid\":1,\"iid\":9,\"value\":\"Mine\"},"
                   "{\"aid\":1,\"iid\":5,\"value\":\"Attic\"}]}"));
        assert(calls == 3 && writes == 3 && written[1].iid == OTHER_NAME && written[2].iid == NEXT_NAME);
    }
}

/* A request with refused and failed writes makes the others and answers for each. */
static void mixed_statuses_test(void) {
    reset();
    failing_iid = VISIBLE;
    assert(!put("{\"characteristics\":[{\"aid\":1,\"iid\":3,\"value\":\"\\ud83d\"},{\"aid\":1,\"iid\":5,\"value\":\"Den\"},"
                "{\"aid\":1,\"iid\":8,\"value\":\"No\"},{\"aid\":1,\"iid\":4,\"value\":1},"
                "{\"aid\":1,\"iid\":99,\"value\":1}]}"));
    assert(calls == 1 && writes == 2 && written[0].iid == NEXT_NAME && written[1].iid == VISIBLE);
    /* Writes refused before the callback come first in the answer. */
    check_statuses((const int[][2]){{NAME, HAP_STATUS_VAL_INVALID}, {READ_ONLY, HAP_STATUS_WR_ON_RDONLY},
                                    {99, HAP_STATUS_RES_ABSENT}, {NEXT_NAME, HAP_STATUS_SUCCESS},
                                    {VISIBLE, HAP_STATUS_COMM_ERR}}, 5);
}

int main(void) {
    string_values_test();
    refused_strings_test();
    data_test();
    one_call_test();
    mixed_statuses_test();
    puts("HomeKit writes: escaped, Unicode and refused strings, reading them back, data, one call and statuses passed");
    return 0;
}
