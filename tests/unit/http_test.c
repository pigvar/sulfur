#define _POSIX_C_SOURCE 200809L
#include "examples/graphics/gltf_remote.h"
#include "examples/graphics/x3d_remote.h"
#include "tests/support/http_server.h"
#include <sulfur/format/asset.h>
#include <sulfur/format/x3d_static_scene.h>
#include <sulfur/event.h>
#include <sulfur/network.h>

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>

static int server_start(void **state)
{
    server *local = calloc(1, sizeof(*local));
    assert_non_null(local);
    assert_true(server_open(local));
    *state = local;
    return 0;
}

static int server_stop(void **state)
{
    server_close(*state);
    free(*state);
    return 0;
}

static sulfur_http_request *get(const server *local, const char *path, const sulfur_http_configuration *config)
{
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/%s", local->port, path);
    sulfur_http_request *request;
    assert_int_equal(sulfur_http_get(url, config, &request), SULFUR_STATUS_SUCCESS);
    return request;
}

static sulfur_status submit(const server *local, const char *path, sulfur_http_client *client,
    const sulfur_http_request_description *desc, sulfur_http_request **request)
{
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/%s", local->port, path);
    return sulfur_http_submit(client, url, NULL, desc, request);
}

static sulfur_http_response poll_complete(sulfur_http_request *request)
{
    sulfur_http_response response = {0};
    sulfur_status status = SULFUR_STATUS_RESOURCE_BUSY;
    for (unsigned i = 0; status == SULFUR_STATUS_RESOURCE_BUSY && i < 1000; ++i) {
        status = sulfur_http_poll(request, &response);
        if (status == SULFUR_STATUS_RESOURCE_BUSY) {
            pause_ms(2);
        }
    }
    assert_int_equal(status, SULFUR_STATUS_SUCCESS);
    sulfur_http_response unwanted;
    assert_int_equal(sulfur_http_poll(request, &unwanted), SULFUR_STATUS_INVALID_ARGUMENT);
    return response;
}

static sulfur_http_response completed(sulfur_http_request *request)
{
    sulfur_http_response response = poll_complete(request);
    sulfur_http_request_destroy(request);
    return response;
}

static void test_completion(void **state)
{
    sulfur_http_response response = completed(get(*state, "good", NULL));
    assert_int_equal(response.result, SULFUR_HTTP_COMPLETE);
    assert_int_equal(response.status_code, 200);
    assert_int_equal(response.size, 5);
    assert_memory_equal(response.body, "<X3D>", 5);
    assert_string_equal(response.content_type, "application/xml");
    assert_non_null(strstr(response.effective_url, "/good"));
    sulfur_http_response_destroy(&response);
    assert_null(response.body);
    sulfur_http_response_destroy(&response);
    response = completed(get(*state, "missing", NULL));
    assert_int_equal(response.result, SULFUR_HTTP_COMPLETE);
    assert_int_equal(response.status_code, 404);
    assert_int_equal(response.size, 7);
    assert_memory_equal(response.body, "missing", 7);
    sulfur_http_response_destroy(&response);
}

static void test_request_methods(void **state)
{
    const char *const methods[] = {"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); ++i) {
        const sulfur_http_request_description desc = {.method = (sulfur_http_method)i};
        sulfur_http_request *request;
        assert_int_equal(submit(*state, "method", NULL, &desc, &request), SULFUR_STATUS_SUCCESS);
        sulfur_http_response response = poll_complete(request);
        assert_int_equal(response.result, SULFUR_HTTP_COMPLETE);
        assert_int_equal(response.status_code, 200);
        const size_t size = i == SULFUR_HTTP_HEAD ? 0 : strlen(methods[i]);
        assert_int_equal(response.size, size);
        if (size != 0) {
            assert_memory_equal(response.body, methods[i], size);
        }
        const sulfur_http_header *headers;
        size_t count, matching = 0;
        assert_int_equal(sulfur_http_response_headers(request, &headers, &count), SULFUR_STATUS_SUCCESS);
        for (size_t j = 0; j < count; ++j) {
            if (strcmp(headers[j].name, "X-Test") == 0) {
                assert_string_equal(headers[j].value, matching == 0 ? "first" : "second");
                ++matching;
            }
        }
        assert_int_equal(matching, 2);
        sulfur_http_response_destroy(&response);
        sulfur_http_request_destroy(request);
    }
    const sulfur_http_header invalid = {"X-Test", "line\r\nbreak"};
    const sulfur_http_request_description desc = {.headers = &invalid, .header_count = 1};
    sulfur_http_request *request;
    assert_int_equal(submit(*state, "method", NULL, &desc, &request), SULFUR_STATUS_INVALID_ARGUMENT);
    assert_null(request);
    const sulfur_http_header custom = {"X-Request", "custom"};
    const sulfur_http_request_description cross_origin = {.headers = &custom, .header_count = 1};
    assert_int_equal(submit(*state, "forbidden", NULL, &cross_origin, &request), SULFUR_STATUS_SUCCESS);
    sulfur_http_response response = completed(request);
    assert_int_equal(response.result, SULFUR_HTTP_URL_REJECTED);
    sulfur_http_response_destroy(&response);
}

typedef struct transfer_data {
    unsigned char bytes[32];
    size_t uploaded, downloaded;
} transfer_data;

static const unsigned char payload[] = {'a', '\0', 'z'};

static size_t upload(void *user, void *buffer, size_t capacity)
{
    transfer_data *data = user;
    if (data->uploaded == sizeof(payload) || capacity == 0) {
        return 0;
    }
    *(unsigned char *)buffer = payload[data->uploaded++];
    return 1;
}

static size_t upload_after_release(void *user, void *buffer, size_t capacity)
{
    mtx_t *gate = user;
    mtx_lock(gate);
    mtx_unlock(gate);
    if (capacity != 0) {
        *(unsigned char *)buffer = 'a';
        return 1;
    }
    return 0;
}

static bool download(void *user, const void *buffer, size_t size)
{
    transfer_data *data = user;
    if (size > sizeof(data->bytes) - data->downloaded) {
        return false;
    }
    memcpy(data->bytes + data->downloaded, buffer, size);
    data->downloaded += size;
    return true;
}

static void test_transfer_bodies(void **state)
{
    const sulfur_http_header header = {"X-Request", "custom"};
    unsigned char body[sizeof(payload)];
    memcpy(body, payload, sizeof(body));
    sulfur_http_request_description desc = {.method = SULFUR_HTTP_PATCH, .headers = &header, .header_count = 1,
        .body = body, .body_size = sizeof(body)};
    sulfur_http_request *request;
    assert_int_equal(submit(*state, "preserve", NULL, &desc, &request), SULFUR_STATUS_SUCCESS);
    memset(body, 0, sizeof(body));
    sulfur_http_response response = completed(request);
    assert_int_equal(response.result, SULFUR_HTTP_COMPLETE);
    assert_int_equal(response.status_code, 200);
    assert_int_equal(response.size, sizeof(payload));
    assert_memory_equal(response.body, payload, sizeof(payload));
    sulfur_http_response_destroy(&response);

    transfer_data data = {0};
    desc.body = NULL;
    desc.upload = upload;
    desc.download = download;
    desc.user = &data;
    assert_int_equal(submit(*state, "upload", NULL, &desc, &request), SULFUR_STATUS_SUCCESS);
    response = completed(request);
    assert_int_equal(response.result, SULFUR_HTTP_COMPLETE);
    assert_int_equal(response.status_code, 200);
    assert_int_equal(response.size, sizeof(payload));
    assert_null(response.body);
    assert_int_equal(data.uploaded, sizeof(payload));
    assert_int_equal(data.downloaded, sizeof(payload));
    assert_memory_equal(data.bytes, payload, sizeof(payload));
    sulfur_http_response_destroy(&response);

    data = (transfer_data){0};
    assert_int_equal(submit(*state, "preserve", NULL, &desc, &request), SULFUR_STATUS_SUCCESS);
    response = completed(request);
    assert_int_equal(response.result, SULFUR_HTTP_TRANSPORT_ERROR);
    assert_int_equal(response.status_code, 307);
    assert_int_equal(data.downloaded, 0);
    sulfur_http_response_destroy(&response);

    data = (transfer_data){0};
    desc.method = SULFUR_HTTP_POST;
    assert_int_equal(submit(*state, "convert", NULL, &desc, &request), SULFUR_STATUS_SUCCESS);
    response = completed(request);
    assert_int_equal(response.result, SULFUR_HTTP_COMPLETE);
    assert_int_equal(response.status_code, 200);
    assert_int_equal(data.downloaded, 5);
    assert_memory_equal(data.bytes, "<X3D>", 5);
    sulfur_http_response_destroy(&response);

    data = (transfer_data){0};
    desc = (sulfur_http_request_description){.download = download, .user = &data};
    assert_int_equal(submit(*state, "method", NULL, &desc, &request), SULFUR_STATUS_SUCCESS);
    response = completed(request);
    assert_int_equal(response.result, SULFUR_HTTP_COMPLETE);
    assert_int_equal(data.downloaded, 3);
    assert_memory_equal(data.bytes, "GET", 3);
    sulfur_http_response_destroy(&response);

    sulfur_http_configuration config;
    sulfur_http_configuration_default(&config);
    config.max_response_bytes = 10;
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/large", ((server *)*state)->port);
    data = (transfer_data){0};
    assert_int_equal(sulfur_http_submit(NULL, url, &config, &desc, &request), SULFUR_STATUS_SUCCESS);
    response = completed(request);
    assert_int_equal(response.result, SULFUR_HTTP_RESPONSE_LIMIT);
    assert_true(data.downloaded <= config.max_response_bytes);
    assert_null(response.body);
    sulfur_http_response_destroy(&response);
}

static void test_connection_reuse(void **state)
{
    sulfur_http_client *client;
    assert_int_equal(sulfur_http_client_create(1, &client), SULFUR_STATUS_SUCCESS);
    for (unsigned char value = '1'; value <= '2'; ++value) {
        sulfur_http_request *request;
        assert_int_equal(submit(*state, "reuse", client, NULL, &request), SULFUR_STATUS_SUCCESS);
        sulfur_http_response response = completed(request);
        assert_int_equal(response.result, SULFUR_HTTP_COMPLETE);
        assert_int_equal(response.status_code, 200);
        assert_int_equal(response.size, 1);
        assert_int_equal(response.body[0], value);
        sulfur_http_response_destroy(&response);
    }
    mtx_t gate;
    assert_int_equal(mtx_init(&gate, mtx_plain), thrd_success);
    mtx_lock(&gate);
    const sulfur_http_request_description desc = {.method = SULFUR_HTTP_POST, .upload = upload_after_release,
        .body_size = 1, .user = &gate};
    sulfur_http_request *active, *extra;
    const sulfur_status submitted = submit(*state, "method", client, &desc, &active);
    const sulfur_status limited = submit(*state, "method", client, NULL, &extra);
    const sulfur_status busy = sulfur_http_client_destroy(client);
    mtx_unlock(&gate);
    assert_int_equal(submitted, SULFUR_STATUS_SUCCESS);
    assert_int_equal(limited, SULFUR_STATUS_RESOURCE_BUSY);
    assert_null(extra);
    assert_int_equal(busy, SULFUR_STATUS_RESOURCE_BUSY);
    sulfur_http_response response = completed(active);
    assert_int_equal(response.result, SULFUR_HTTP_COMPLETE);
    assert_int_equal(response.status_code, 200);
    sulfur_http_response_destroy(&response);
    mtx_destroy(&gate);
    assert_int_equal(sulfur_http_client_destroy(client), SULFUR_STATUS_SUCCESS);
}

static void http_ready(sulfur_http_request *request, void *user)
{
    unsigned *called = user;
    ++*called;
    sulfur_http_response response;
    assert_int_equal(sulfur_http_poll(request, &response), SULFUR_STATUS_SUCCESS);
    assert_int_equal(response.status_code, 200);
    sulfur_http_response_destroy(&response);
    sulfur_http_request_destroy(request);
}

static void test_event_completion(void **state)
{
    sulfur_event_context *events;
    sulfur_event_loop *loop;
    assert_int_equal(sulfur_event_context_create(NULL, &events), SULFUR_STATUS_SUCCESS);
    assert_int_equal(sulfur_event_loop_create(events, NULL, &loop), SULFUR_STATUS_SUCCESS);
    for (unsigned i = 0; i < 2; ++i) {
        sulfur_http_request *request = get(*state, i == 0 ? "slow" : "good", NULL);
        unsigned called = 0;
        if (i == 1) {
            assert_int_equal(sulfur_http_request_attach_event_loop(request, loop, http_ready, &called),
                SULFUR_STATUS_SUCCESS);
            assert_int_equal(sulfur_http_request_detach_event_loop(request), SULFUR_STATUS_SUCCESS);
            pause_ms(10);
            assert_int_equal(sulfur_event_loop_poll(loop), SULFUR_STATUS_SUCCESS);
            assert_int_equal(called, 0);
        }
        assert_int_equal(sulfur_http_request_attach_event_loop(request, loop, http_ready, &called),
            SULFUR_STATUS_SUCCESS);
        struct timespec started, current;
        assert_int_equal(timespec_get(&started, TIME_UTC), TIME_UTC);
        current = started;
        while (called == 0 && current.tv_sec - started.tv_sec < 3) {
            assert_int_equal(sulfur_event_loop_wait_timeout(loop, 500000000), SULFUR_STATUS_SUCCESS);
            assert_int_equal(timespec_get(&current, TIME_UTC), TIME_UTC);
        }
        assert_int_equal(called, 1);
        assert_int_equal(sulfur_event_loop_poll(loop), SULFUR_STATUS_SUCCESS);
        assert_int_equal(called, 1);
    }
    sulfur_event_loop_destroy(loop);
    sulfur_event_context_destroy(events);
}

static void test_limits(void **state)
{
    sulfur_http_configuration config;
    sulfur_http_configuration_default(&config);
    config.max_response_bytes = 10;
    sulfur_http_response response = completed(get(*state, "large", &config));
    assert_int_equal(response.result, SULFUR_HTTP_RESPONSE_LIMIT);
    assert_true(response.size <= 10);
    assert_non_null(strstr(response.diagnostic, "byte limit"));
    sulfur_http_response_destroy(&response);

    config.transfer_timeout_ms = 30;
    config.connect_timeout_ms = 10;
    response = completed(get(*state, "slow", &config));
    assert_int_equal(response.result, SULFUR_HTTP_TIMEOUT);
    assert_true(response.diagnostic[0] != '\0');
    sulfur_http_response_destroy(&response);
}

static void test_cancel(void **state)
{
    sulfur_http_request *request = get(*state, "slow", NULL);
    sulfur_http_response response;
    assert_int_equal(sulfur_http_poll(request, &response), SULFUR_STATUS_RESOURCE_BUSY);
    pause_ms(15);
    sulfur_http_cancel(request);
    response = completed(request);
    assert_int_equal(response.result, SULFUR_HTTP_CANCELLED);
    sulfur_http_response_destroy(&response);
    sulfur_http_request_destroy(get(*state, "slow", NULL));
    sulfur_http_request_destroy(NULL);
}

static void test_redirects(void **state)
{
    sulfur_http_configuration config;
    sulfur_http_configuration_default(&config);
    const char *hosts[] = {"127.0.0.1"};
    config.allowed_hosts = hosts;
    config.allowed_host_count = 1;
    config.max_redirects = 1;

    sulfur_http_response response = completed(get(*state, "redirect", &config));
    assert_int_equal(response.result, SULFUR_HTTP_COMPLETE);
    assert_int_equal(response.status_code, 200);
    assert_non_null(strstr(response.effective_url, "/good"));
    assert_memory_equal(response.body, "<X3D>", 5);
    sulfur_http_response_destroy(&response);
    response = completed(get(*state, "loop", &config));
    assert_int_equal(response.result, SULFUR_HTTP_REDIRECT_LIMIT);
    assert_int_equal(response.status_code, 307);
    sulfur_http_response_destroy(&response);
    response = completed(get(*state, "forbidden", &config));
    assert_int_equal(response.result, SULFUR_HTTP_URL_REJECTED);
    sulfur_http_response_destroy(&response);
    response = completed(get(*state, "file", NULL));
    assert_int_equal(response.result, SULFUR_HTTP_URL_REJECTED);
    sulfur_http_response_destroy(&response);

    config.require_https = true;
    sulfur_http_request *bad;
    assert_int_equal(sulfur_http_get("http://127.0.0.1/", &config, &bad), SULFUR_STATUS_INVALID_ARGUMENT);
    assert_null(bad);
    assert_int_equal(sulfur_http_get("https://127.0.0.1:444/", &config, &bad), SULFUR_STATUS_INVALID_ARGUMENT);
    assert_int_equal(sulfur_http_get("https://user@127.0.0.1/", &config, &bad), SULFUR_STATUS_INVALID_ARGUMENT);
    assert_int_equal(sulfur_http_get("file:///tmp/missing", NULL, &bad), SULFUR_STATUS_INVALID_ARGUMENT);
}

struct asset_http_read {
    const char *url;
    const sulfur_http_configuration *policy;
    sulfur_asset_resource resource;
};

static sulfur_status load_http_asset(void *user)
{
    struct asset_http_read *read = user;
    const sulfur_asset_load_options options = {.http = read->policy};
    sulfur_asset_location location;
    return sulfur_asset_resolve(NULL, read->url, 128, &options, &read->resource, &location);
}

static void test_asset_http_cache(void **state)
{
    const server *fixture = *state;
    char url[96], effective[96], ephemeral[96];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/redirect", fixture->port);
    snprintf(effective, sizeof(effective), "http://127.0.0.1:%u/good", fixture->port);
    snprintf(ephemeral, sizeof(ephemeral), "http://127.0.0.1:%u/no-store", fixture->port);
    sulfur_http_configuration policy;
    sulfur_http_configuration_default(&policy);
    policy.allowed_hosts = (const char *const[]){"127.0.0.1"};
    policy.allowed_host_count = 1U;
    sulfur_asset_cache *cache;
    assert_int_equal(sulfur_asset_cache_create(0, &cache), SULFUR_STATUS_SUCCESS);
    struct asset_http_read first = {.url = effective, .policy = &policy};
    struct asset_http_read second = {.url = url, .policy = &policy};
    assert_int_equal(sulfur_asset_cache_run(cache, load_http_asset, &first), SULFUR_STATUS_SUCCESS);
    assert_int_equal(sulfur_asset_cache_run(cache, load_http_asset, &second), SULFUR_STATUS_SUCCESS);
    assert_ptr_equal(first.resource.data, second.resource.data);
    sulfur_asset_resource_release(&second.resource);
    assert_int_equal(sulfur_asset_cache_invalidate(cache, NULL, url), SULFUR_STATUS_SUCCESS);
    second.url = effective;
    assert_int_equal(sulfur_asset_cache_run(cache, load_http_asset, &second), SULFUR_STATUS_SUCCESS);
    assert_ptr_not_equal(first.resource.data, second.resource.data);
    assert_memory_equal(first.resource.data, "<X3D>", 5);
    sulfur_asset_resource_release(&first.resource);
    sulfur_asset_resource_release(&second.resource);

    first.url = ephemeral;
    second.url = ephemeral;
    assert_int_equal(sulfur_asset_cache_run(cache, load_http_asset, &first), SULFUR_STATUS_SUCCESS);
    assert_int_equal(sulfur_asset_cache_run(cache, load_http_asset, &second), SULFUR_STATUS_SUCCESS);
    assert_ptr_not_equal(first.resource.data, second.resource.data);
    assert_memory_equal(first.resource.data, "fresh", 5);
    sulfur_asset_resource_release(&first.resource);
    sulfur_asset_resource_release(&second.resource);
    sulfur_asset_cache_destroy(cache);
}

static void test_url_resolution(void **state)
{
    (void)state;
    sulfur_http_configuration config;
    sulfur_http_configuration_default(&config);
    const char *hosts[] = {"www.web3d.org"};
    config.require_https = true;
    config.allowed_hosts = hosts;
    config.allowed_host_count = 1;
    const char *base = "https://www.web3d.org/archive/redirect/chapter/model.x3d";
    char *url = NULL;
    assert_int_equal(sulfur_http_resolve_url(base, "../images/earth.png#fragment", &config, &url), SULFUR_STATUS_SUCCESS);
    assert_string_equal(url, "https://www.web3d.org/archive/redirect/images/earth.png");
    free(url);
    assert_int_equal(sulfur_http_resolve_url(base, "../images/my%20art 2.png#preview", &config, &url), SULFUR_STATUS_SUCCESS);
    assert_string_equal(url, "https://www.web3d.org/archive/redirect/images/my%20art%202.png");
    free(url);
    assert_int_equal(sulfur_http_resolve_url(base, "//www.web3d.org/published/scene.x3d", &config, &url),
        SULFUR_STATUS_SUCCESS);
    assert_string_equal(url, "https://www.web3d.org/published/scene.x3d");
    free(url);
    const char *absolute = "https://www.web3d.org:443/published/scene.x3d?edition=3#entry";
    assert_int_equal(sulfur_http_resolve_url("local.x3d", absolute, &config, &url), SULFUR_STATUS_SUCCESS);
    assert_string_equal(url, "https://www.web3d.org/published/scene.x3d?edition=3");
    free(url);
    assert_int_equal(sulfur_http_resolve_url(NULL, absolute, &config, &url), SULFUR_STATUS_SUCCESS);
    free(url);
    assert_int_equal(sulfur_http_resolve_url("local.x3d", "relative.x3d", &config, &url), SULFUR_STATUS_INVALID_ARGUMENT);
    assert_null(url);
    const char *blocked[] = {"http://www.web3d.org/image.png", "//outside.example/image.png", "file:///tmp/image.png",
        "https://user@www.web3d.org/image.png", "https://www.web3d.org:4430/image.png",
        "//outside.example/image copy.png", "https://user@www.web3d.org/image copy.png"};
    for (size_t i = 0; i < sizeof(blocked) / sizeof(*blocked); ++i) {
        assert_int_equal(sulfur_http_resolve_url(base, blocked[i], &config, &url), SULFUR_STATUS_INVALID_ARGUMENT);
        assert_null(url);
    }
}

static void test_unicode_url_resolution(void **state)
{
    (void)state;
    const char *base = "https://example.test/素材/章 1/model.gltf?old=1#preview";
    const struct {
        const char *reference;
        const char *expected;
    } cases[] = {
        {"../Unicode❤♻Binary.bin", "https://example.test/%E7%B4%A0%E6%9D%90/Unicode%E2%9D%A4%E2%99%BBBinary.bin"},
        {"画%20🎨.png", "https://example.test/%E7%B4%A0%E6%9D%90/%E7%AB%A0%201/%E7%94%BB%20%F0%9F%8E%A8.png"},
        {"/café/色.png?q=青&escaped=%2F%3F%23&plus=a+b#色",
         "https://example.test/caf%C3%A9/%E8%89%B2.png?q=%E9%9D%92&escaped=%2F%3F%23&plus=a+b"},
        {"?q=青&path=/a?b", "https://example.test/%E7%B4%A0%E6%9D%90/%E7%AB%A0%201/model.gltf?q=%E9%9D%92&path=/a?b"},
        {"//other.test/café/色.png", "https://other.test/caf%C3%A9/%E8%89%B2.png"},
        {"https://other.test/café/色%2F%23.png?q=青&literal=%25",
         "https://other.test/caf%C3%A9/%E8%89%B2%2F%23.png?q=%E9%9D%92&literal=%25"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        char *url = NULL;
        assert_int_equal(sulfur_url_resolve(base, cases[i].reference, &url), SULFUR_STATUS_SUCCESS);
        assert_string_equal(url, cases[i].expected);
        free(url);
    }
    const char *escaped = "https://other.test/caf%c3%a9/%E8%89%B2.png?q=%E9%9D%92&x=%252F";
    char *resolved = NULL;
    assert_int_equal(sulfur_url_resolve(base, escaped, &resolved), SULFUR_STATUS_SUCCESS);
    /* Newer libcurl releases write the hexadecimal digits of an existing escape in upper case. */
    if (strcmp(resolved, "https://other.test/caf%C3%A9/%E8%89%B2.png?q=%E9%9D%92&x=%252F") != 0) {
        assert_string_equal(resolved, escaped);
    }
    free(resolved);

    sulfur_http_configuration http;
    sulfur_http_configuration_default(&http);
    const sulfur_asset_load_options options = {.http = &http};
    const char expected_data[] = "❤♻?&+";
    sulfur_asset_resource resource;
    sulfur_asset_location location;
    assert_int_equal(sulfur_asset_resolve(base, "data:text/plain,❤%E2%99%BB?&+", sizeof(expected_data) - 1,
        &options, &resource, &location), SULFUR_STATUS_SUCCESS);
    assert_int_equal(resource.size, sizeof(expected_data) - 1);
    assert_memory_equal(resource.data, expected_data, resource.size);
    sulfur_asset_resource_release(&resource);
}

static sulfur_status open_local_scene(x3d_remote_scene *scene, const server *local, const char *path)
{
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/%s", local->port, path);
    return x3d_remote_open(scene, url);
}

static bool cancel_scene(void *user)
{
    unsigned *polls = user;
    return ++*polls > 2;
}

static void test_image_case_retry_keeps_query(void **state)
{
    const server *local = *state;
    char url[192];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/textures/blueRockfishPatch.jpg?format=raw", local->port);
    sulfur_http_configuration http;
    sulfur_http_configuration_default(&http);
    http.require_https = false;
    http.no_cache = true;
    const char *hosts[] = {"127.0.0.1"};
    http.allowed_hosts = hosts;
    http.allowed_host_count = 1;
    const sulfur_asset_load_options options = {.http = &http};
    sulfur_asset_resource resource = {0};
    sulfur_asset_location location = {0};
    assert_int_equal(sulfur_asset_resolve(NULL, url, 64, &options, &resource, &location), SULFUR_STATUS_SUCCESS);
    assert_int_equal(resource.size, 4);
    assert_memory_equal(resource.data, "jpeg", 4);
    sulfur_asset_resource_release(&resource);
}

static void test_x3d_remote(void **state)
{
    x3d_remote_scene scene = {0};
    x3d_remote_http_config(&scene.http, "http://127.0.0.1:");

    assert_int_equal(open_local_scene(&scene, *state, "scene"), SULFUR_STATUS_SUCCESS);
    assert_non_null(strstr(sulfur_x3d_get_information(sulfur_x3d_get_source_document(sulfur_scene_document_get_x3d(scene.document)))->source, "/archive/root.x3d"));
    assert_int_equal(sulfur_x3d_get_scene_information(sulfur_scene_document_get_x3d(scene.document))->document_count, 2);
    assert_int_equal(sulfur_x3d_get_scene_information(sulfur_scene_document_get_x3d(scene.document))->unsupported_count, 0);
    const sulfur_scene_asset *asset = sulfur_x3d_get_scene(sulfur_scene_document_get_x3d(scene.document));
    assert_int_equal(asset->mesh_count, 1);
    assert_int_equal(asset->material_image_count, 1);
    const server *local = *state;
    assert_int_equal(atomic_load(&local->requests), 7);
    const sulfur_x3d_scene_information *loaded = sulfur_x3d_get_scene_information(sulfur_scene_document_get_x3d(scene.document));
    assert_int_equal(loaded->diagnostic_count, 2);
    assert_true(loaded->diagnostics[0].recovered);
    assert_string_equal(loaded->diagnostics[0].reason, "HTTP 404");
    assert_non_null(strstr(loaded->diagnostics[0].effective_url, "/archive/absent.x3d"));
    assert_true(loaded->diagnostics[1].recovered);
    assert_non_null(strstr(loaded->diagnostics[1].effective_url, "/good"));
    assert_non_null(strstr(sulfur_x3d_get_document_source(sulfur_scene_document_get_x3d(scene.document), 1), "/published/panel.x3d"));
    x3d_remote_close(&scene);
    assert_null(scene.document);

    assert_int_equal(open_local_scene(&scene, *state, "sphere.x3d"), SULFUR_STATUS_SUCCESS);
    const sulfur_x3d_scene_information *info = sulfur_x3d_get_scene_information(sulfur_scene_document_get_x3d(scene.document));
    assert_int_equal(info->document_count, 1);
    assert_int_equal(info->inline_failure_count, 1);
    assert_non_null(strstr(info->first_inline_failure.reason, "missing.x3d"));
    assert_int_equal(sulfur_x3d_get_scene(sulfur_scene_document_get_x3d(scene.document))->material_image_count, 0);
    assert_int_equal(atomic_load(&local->requests), 9);
    x3d_remote_close(&scene);

    assert_int_equal(open_local_scene(&scene, *state, "missing.x3d"), SULFUR_STATUS_TRANSFER_FAILED);
    assert_string_equal(scene.diagnostic.reason, "HTTP 404");
    assert_int_equal(open_local_scene(&scene, *state, "good"), SULFUR_STATUS_INVALID_ARGUMENT);
    assert_int_not_equal(scene.diagnostic.kind, SULFUR_SCENE_DOCUMENT_DIAGNOSTIC_NONE);
    scene.http.transfer_timeout_ms = 30;
    scene.http.connect_timeout_ms = 20;
    assert_int_equal(open_local_scene(&scene, *state, "slow"), SULFUR_STATUS_TRANSFER_FAILED);
    assert_string_equal(scene.diagnostic.reason, "Request timed out");
    scene.http.transfer_timeout_ms = 1000;
    unsigned polls = 0;
    scene.cancelled = cancel_scene;
    scene.cancel_user = &polls;
    assert_int_equal(open_local_scene(&scene, *state, "slow"), SULFUR_STATUS_RESOURCE_BUSY);
    assert_null(scene.document);
}

static void test_x3d_remote_reload(void **state)
{
    x3d_remote_scene scene = {0};
    x3d_remote_http_config(&scene.http, "http://127.0.0.1:");
    const char *titles[] = {"Load 1", "Load 2"};
    const server *local = *state;
    for (unsigned i = 0; i < sizeof(titles)/sizeof(titles[0]); ++i) {
        assert_int_equal(open_local_scene(&scene, *state, "scene"), SULFUR_STATUS_SUCCESS);
        assert_string_equal(scene.label, "remote XML");
        assert_string_equal(sulfur_x3d_get_information(sulfur_x3d_get_source_document(sulfur_scene_document_get_x3d(scene.document)))->title, titles[i]);
        assert_int_equal(sulfur_x3d_get_scene_information(sulfur_scene_document_get_x3d(scene.document))->document_count, 2);
        const sulfur_scene_asset *asset = sulfur_x3d_get_scene(sulfur_scene_document_get_x3d(scene.document));
        assert_int_equal(asset->material_image_count, 1);
        assert_int_equal(asset->mesh_count, 1);
        assert_float_equal(asset->meshes[0].geometry.bounds.box.max.x, .5f*(i+1), 0);
        assert_int_equal(atomic_load(&local->requests), 7 * (i + 1));
        assert_int_equal(open_local_scene(&scene, *state, "scene"), SULFUR_STATUS_INVALID_ARGUMENT);
        x3d_remote_close(&scene);
    }
}

static void test_gltf_catalog_unicode(void **state)
{
    (void)state;
    const char raw[] =
        "[{\"name\":\"Unicode\xE2\x9D\xA4\xE2\x99\xBBTest\","
        "\"label\":\"Unicode\\u2764\\u267BTest\","
        "\"variants\":{\"glTF\":\"Unicode\xE2\x9D\xA4\xE2\x99\xBBTest.gltf\"}}]";
    gltf_catalog catalog = {0};
    assert_int_equal(gltf_catalog_parse_json(raw, sizeof(raw) - 1U,
        "https://example.test/Models/", &catalog), SULFUR_STATUS_SUCCESS);
    assert_int_equal(catalog.count, 1);
    assert_string_equal(catalog.entries[0].name, "Unicode\xE2\x9D\xA4\xE2\x99\xBBTest");
    assert_string_equal(catalog.entries[0].label, "Unicode\xE2\x9D\xA4\xE2\x99\xBBTest");
    char url[256];
    assert_true(gltf_catalog_model_url(&catalog, 0, 0, url, sizeof(url)));
    assert_string_equal(url,
        "https://example.test/Models/Unicode%E2%9D%A4%E2%99%BBTest/glTF/Unicode%E2%9D%A4%E2%99%BBTest.gltf");
    gltf_catalog_destroy(&catalog);

    const char broken[] = "[{\"name\":\"\xE2\x9D\",\"variants\":{\"glTF\":\"a.gltf\"}}]";
    assert_int_equal(gltf_catalog_parse_json(broken, sizeof(broken) - 1U, NULL, &catalog),
        SULFUR_STATUS_INVALID_ARGUMENT);
}

static void test_gltf_remote(void **state)
{
    const server *local = *state;
    sulfur_http_configuration http;
    gltf_remote_http_config(&http, "http://127.0.0.1:");

    char index_url[128];
    snprintf(index_url, sizeof(index_url), "http://127.0.0.1:%u/gltf/model-index.json", local->port);
    gltf_catalog catalog = {0};
    char diag[256] = "";
    assert_int_equal(gltf_catalog_fetch(&http, index_url, NULL, NULL, &catalog, diag), SULFUR_STATUS_SUCCESS);
    assert_int_equal(catalog.count, 1);
    assert_true(catalog.from_remote_index);
    assert_string_equal(catalog.entries[0].name, "BoxPair");
    assert_int_equal(catalog.entries[0].variant_count, 2);
    assert_string_equal(catalog.entries[0].variants[0].kind, "glTF");
    assert_string_equal(catalog.entries[0].variants[1].kind, "glTF-Binary");
    assert_int_equal(gltf_catalog_find_model(&catalog, "boxpair"), 0);
    assert_int_equal(gltf_catalog_find_variant(&catalog.entries[0], "glTF-Binary"), 1);

    char gltf_url[256], glb_url[256];
    assert_true(gltf_catalog_model_url(&catalog, 0, 0, gltf_url, sizeof(gltf_url)));
    assert_true(gltf_catalog_model_url(&catalog, 0, 1, glb_url, sizeof(glb_url)));

    gltf_remote_scene scene = {.http = http};
    assert_int_equal(gltf_remote_open(&scene, gltf_url, 0), SULFUR_STATUS_SUCCESS);
    assert_non_null(scene.document);
    assert_string_equal(scene.label, "remote glTF");
    assert_true(scene.metadata.parsed);
    assert_false(scene.metadata.is_glb);
    assert_int_equal(scene.metadata.scene_count, 2);
    assert_string_equal(scene.metadata.scene_names[1], "Second Scene");
    assert_int_equal(scene.metadata.extensions_used_count, 2);
    assert_int_equal(scene.metadata.supported_used_count, 1);
    assert_int_equal(scene.metadata.unsupported_used_count, 1);
    assert_int_equal(scene.external_requests, 2);
    const sulfur_scene_asset *asset = sulfur_scene_document_get_scene(scene.document);
    assert_non_null(asset);
    assert_int_equal(asset->mesh_count, 1);
    assert_int_equal(asset->material_image_count, 1);
    assert_int_equal(asset->material_variant_count, 2);

    const unsigned requests_before_switch = atomic_load(&local->requests);
    assert_int_equal(gltf_remote_reopen_scene(&scene, 2), SULFUR_STATUS_SUCCESS);
    assert_int_equal(scene.scene_selection, 2);
    assert_int_equal(atomic_load(&local->requests), requests_before_switch);
    assert_true(scene.cache_hits >= 2);
    gltf_remote_close(&scene);
    assert_null(scene.document);

    assert_int_equal(gltf_remote_open(&scene, glb_url, 0), SULFUR_STATUS_SUCCESS);
    assert_string_equal(scene.label, "remote GLB");
    assert_true(scene.metadata.is_glb);
    assert_int_equal(scene.external_requests, 0);
    assert_int_equal(sulfur_scene_document_get_scene(scene.document)->mesh_count, 1);
    gltf_remote_close(&scene);

    gltf_remote_scene restricted = {0};
    gltf_remote_http_config(&restricted.http, NULL);
    assert_int_equal(gltf_remote_open(&restricted, "https:/localhost/model.gltf", 0), SULFUR_STATUS_INVALID_ARGUMENT);
    assert_null(restricted.document);
    gltf_remote_close(&restricted);

    char bad_url[128];
    snprintf(bad_url, sizeof(bad_url), "http://127.0.0.1:%u/gltf/unsupported.gltf", local->port);
    assert_int_equal(gltf_remote_open(&scene, bad_url, 0), SULFUR_STATUS_UNSUPPORTED);
    assert_null(scene.document);
    assert_true(scene.metadata.parsed);
    assert_int_equal(scene.metadata.unsupported_required_count, 1);
    assert_int_equal(scene.diagnostic.kind, SULFUR_SCENE_DOCUMENT_DIAGNOSTIC_UNSUPPORTED);
    gltf_remote_close(&scene);

    snprintf(bad_url, sizeof(bad_url), "http://127.0.0.1:%u/gltf/missing.gltf", local->port);
    assert_int_equal(gltf_remote_open(&scene, bad_url, 0), SULFUR_STATUS_TRANSFER_FAILED);
    assert_string_equal(scene.diagnostic.reason, "HTTP 404");
    gltf_remote_close(&scene);

    unsigned polls = 0;
    scene.cancelled = cancel_scene;
    scene.cancel_user = &polls;
    snprintf(bad_url, sizeof(bad_url), "http://127.0.0.1:%u/slow", local->port);
    assert_int_equal(gltf_remote_open(&scene, bad_url, 0), SULFUR_STATUS_RESOURCE_BUSY);
    gltf_remote_close(&scene);

    gltf_catalog_destroy(&catalog);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_url_resolution),
        cmocka_unit_test(test_unicode_url_resolution),
        cmocka_unit_test(test_gltf_catalog_unicode),
        cmocka_unit_test_setup_teardown(test_completion, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_request_methods, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_transfer_bodies, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_connection_reuse, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_event_completion, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_limits, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_cancel, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_redirects, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_asset_http_cache, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_image_case_retry_keeps_query, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_x3d_remote, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_x3d_remote_reload, server_start, server_stop),
        cmocka_unit_test_setup_teardown(test_gltf_remote, server_start, server_stop),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
