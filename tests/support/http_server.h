#ifndef SULFUR_TEST_HTTP_SERVER_H
#define SULFUR_TEST_HTTP_SERVER_H

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#undef near
#undef far
#define MSG_NOSIGNAL 0
#define close_socket closesocket
typedef SOCKET socket_handle;
typedef int transfer_size;
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#define INVALID_SOCKET (-1)
#define close_socket close
typedef int socket_handle;
typedef size_t transfer_size;
#endif

typedef struct server {
    socket_handle listener;
    uint16_t port;
    thrd_t worker;
    atomic_uint requests;
} server;

static inline void pause_ms(long ms)
{
    struct timespec delay = {.tv_sec = ms / 1000, .tv_nsec = ms % 1000 * 1000000};
    thrd_sleep(&delay, NULL);
}

static inline void reply_bytes(socket_handle client, const char *response, size_t left)
{
    while (left != 0) {
        const long long sent = send(client, response, (transfer_size)left, MSG_NOSIGNAL);
        if (sent <= 0) {
            break;
        }
        response += sent;
        left -= (size_t)sent;
    }
}

static inline void reply(socket_handle client, const char *response)
{
    reply_bytes(client, response, strlen(response));
}

static inline void reply_xml(socket_handle client, const char *body)
{
    char header[160];
    snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Type: model/x3d+xml\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n", strlen(body));
    reply(client, header);
    reply(client, body);
}

static inline bool read_request(socket_handle client, char *buffer, size_t capacity)
{
    size_t used = 0;
    buffer[0] = '\0';
    while (used < capacity - 1) {
        const long long received = recv(client, buffer + used, (transfer_size)(capacity - 1 - used), 0);
        if (received <= 0) {
            return false;
        }
        used += (size_t)received;
        buffer[used] = '\0';
        const char *end = strstr(buffer, "\r\n\r\n");
        if (end != NULL) {
            const char *field = strstr(buffer, "\r\nContent-Length: ");
            const unsigned long length = field != NULL && field < end ? strtoul(field + 18, NULL, 10) : 0;
            if (used - (size_t)(end + 4 - buffer) >= length) {
                return true;
            }
        }
    }
    return false;
}

static inline int serve(void *user)
{
    server *local = user;
    socket_handle client;
    unsigned scene_loads = 0;
    while ((client = accept(local->listener, NULL, NULL)) != INVALID_SOCKET) {
#ifdef _WIN32
        const DWORD timeout = 250;
#else
        const struct timeval timeout = {.tv_usec = 250000};
#endif
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const void *)&timeout, sizeof(timeout));
        char request[4096] = {0};
        if (!read_request(client, request, sizeof(request))) {
            close_socket(client);
            continue;
        }
        atomic_fetch_add(&local->requests, 1U);
        if (strncmp(request, "GET /reuse ", 11) == 0) {
            reply(client, "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\n1");
            if (read_request(client, request, sizeof(request)) && strncmp(request, "GET /reuse ", 11) == 0) {
                reply(client, "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nConnection: close\r\n\r\n2");
            }
        } else if (strstr(request, " /method ") != NULL) {
            const char *method_end = strchr(request, ' ');
            const bool head = strncmp(request, "HEAD ", 5) == 0;
            char header[200];
            snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n"
                "X-Test: first\r\nX-Test: second\r\nLocation: /good\r\nConnection: close\r\n\r\n",
                (size_t)(method_end - request));
            reply(client, header);
            if (!head) {
                reply_bytes(client, request, (size_t)(method_end - request));
            }
        } else if (strncmp(request, "PATCH /upload ", 14) == 0) {
            const char payload[] = {'a', '\0', 'z'};
            const char *body = strstr(request, "\r\n\r\n") + 4;
            if (memcmp(body, payload, sizeof(payload)) == 0 &&
                strstr(request, "\r\nX-Request: custom\r\n") != NULL) {
                reply(client, "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: close\r\n\r\n");
                reply_bytes(client, payload, sizeof(payload));
            } else {
                reply(client, "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            }
        } else if (strncmp(request, "PATCH /preserve ", 16) == 0) {
            reply(client, "HTTP/1.1 307 Temporary Redirect\r\nLocation: /upload\r\n"
                "Content-Length: 3\r\nConnection: close\r\n\r\nold");
        } else if (strncmp(request, "POST /convert ", 14) == 0) {
            reply(client, "HTTP/1.1 303 See Other\r\nLocation: /good\r\n"
                "Content-Length: 3\r\nConnection: close\r\n\r\nold");
        } else if (strncmp(request, "GET /good ", 10) == 0) {
            reply(client, "HTTP/1.1 200 OK\r\nContent-Type: application/xml\r\nContent-Length: 5\r\n"
                "Connection: close\r\n\r\n<X3D>");
        } else if (strncmp(request, "GET /redirect ", 14) == 0) {
            reply(client, "HTTP/1.1 302 Found\r\nLocation: /good\r\nContent-Length: 3\r\nConnection: close\r\n\r\nold");
        } else if (strncmp(request, "GET /no-store ", 14) == 0) {
            reply(client, "HTTP/1.1 200 OK\r\nCache-Control: no-store\r\n"
                "Content-Length: 5\r\nConnection: close\r\n\r\nfresh");
        } else if (strncmp(request, "GET /loop ", 10) == 0) {
            reply(client, "HTTP/1.1 307 Temporary Redirect\r\nLocation: /loop\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else if (strncmp(request, "GET /forbidden ", 15) == 0) {
            reply(client, "HTTP/1.1 302 Found\r\nLocation: http://localhost:1/\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else if (strncmp(request, "GET /file ", 10) == 0) {
            reply(client, "HTTP/1.1 302 Found\r\nLocation: file:///missing\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else if (strncmp(request, "GET /large ", 11) == 0) {
            reply(client, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n"
                "\r\n8\r\n12345678\r\n8\r\n12345678\r\n0\r\n\r\n");
        } else if (strncmp(request, "GET /slow ", 10) == 0) {
            pause_ms(230);
            reply(client, "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\nslow");
        } else if (strncmp(request, "GET /scene ", sizeof("GET /scene ") - 1) == 0) {
            reply(client, "HTTP/1.1 302 Found\r\nLocation: /archive/root.x3d\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else if (strncmp(request, "GET /X3dForWebAuthors/", sizeof("GET /X3dForWebAuthors/") - 1) == 0) {
            reply(client, "HTTP/1.1 302 Found\r\nLocation: /archive/root.x3d\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else if (strncmp(request, "GET /archive/root.x3d ", sizeof("GET /archive/root.x3d ") - 1) == 0) {
            if (strstr(request, "\r\nCache-Control: no-cache, no-store\r\n") == NULL) {
                reply(client, "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            } else {
                char body[384];
                snprintf(body, sizeof(body), "<X3D profile='Immersive' version='4.0'>"
                    "<head><meta name='title' content='Load %u'/></head><Scene>"
                    "<Inline url='&quot;absent.x3d&quot; &quot;../good&quot; "
                    "&quot;http://127.0.0.1:%u/archive/panel.x3d&quot;'/></Scene></X3D>", ++scene_loads, local->port);
                reply_xml(client, body);
            }
        } else if (strncmp(request, "GET /archive/panel.x3d ", sizeof("GET /archive/panel.x3d ") - 1) == 0) {
            reply(client, "HTTP/1.1 302 Found\r\nLocation: /published/panel.x3d\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else if (strncmp(request, "GET /published/panel.x3d ", sizeof("GET /published/panel.x3d ") - 1) == 0) {
            char body[256];
            snprintf(body, sizeof(body), "<X3D profile='Immersive' version='4.0'><Scene><Shape><Appearance>"
                "<ImageTexture url='&quot;textures/panel.png&quot;'/></Appearance><Box size='%u 2 2'/></Shape></Scene></X3D>",
                scene_loads);
            reply_xml(client, body);
        } else if (strncmp(request, "GET /published/textures/panel.png ", sizeof("GET /published/textures/panel.png ") - 1) == 0) {
            if (strstr(request, "\r\nCache-Control: no-cache, no-store\r\n") == NULL) {
                reply(client, "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                close_socket(client);
                continue;
            }
            static const unsigned char image[] = {
                0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
                0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
                0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xde, 0x00, 0x00, 0x00,
                0x0c, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x70, 0x74, 0x72, 0x06,
                0x00, 0x01, 0x8e, 0x00, 0xc7, 0xa2, 0x27, 0xb5, 0xb9, 0x00, 0x00, 0x00,
                0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
            };
            char header[128];
            snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\n"
                "Content-Length: %zu\r\nConnection: close\r\n\r\n", sizeof(image));
            reply(client, header);
            reply_bytes(client, (const char *)image, sizeof(image));
        } else if (strncmp(request, "GET /sphere.x3d ", sizeof("GET /sphere.x3d ") - 1) == 0) {
            reply_xml(client, "<X3D profile='Immersive' version='4.0'><Scene>"
                "<Shape><Sphere/></Shape><Inline url='&quot;missing.x3d&quot;'/></Scene></X3D>");
        } else if (strncmp(request, "GET /gltf/model-index.json ", sizeof("GET /gltf/model-index.json ") - 1) == 0) {
            static const char index_json[] =
                "[{\"label\":\"Box Pair\",\"name\":\"BoxPair\",\"tags\":[\"core\",\"variants\"],"
                "\"variants\":{\"glTF-Binary\":\"BoxPair.glb\",\"glTF\":\"BoxPair.gltf\"}}]";
            char header[160];
            snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                "Content-Length: %zu\r\nConnection: close\r\n\r\n", sizeof(index_json) - 1U);
            reply(client, header);
            reply_bytes(client, index_json, sizeof(index_json) - 1U);
        } else if (strncmp(request, "GET /gltf/BoxPair/glTF/BoxPair.gltf ",
                       sizeof("GET /gltf/BoxPair/glTF/BoxPair.gltf ") - 1) == 0) {
            static const char gltf_json[] =
                "{\"asset\":{\"version\":\"2.0\",\"generator\":\"Sulfur test\"},"
                "\"extensionsUsed\":[\"KHR_materials_variants\",\"EXT_demo_optional\"],"
                "\"extensions\":{\"KHR_materials_variants\":{\"variants\":[{\"name\":\"Warm\"},{\"name\":\"Cool\"}]}},"
                "\"scene\":0,\"scenes\":[{\"name\":\"First Scene\",\"nodes\":[0]},{\"name\":\"Second Scene\",\"nodes\":[1]}],"
                "\"nodes\":[{\"name\":\"TriA\",\"mesh\":0},{\"name\":\"TriB\",\"mesh\":0,\"translation\":[1,0,0]}],"
                "\"meshes\":[{\"name\":\"TriMesh\",\"primitives\":[{\"attributes\":{\"POSITION\":0,\"TEXCOORD_0\":1},"
                "\"material\":0,\"extensions\":{\"KHR_materials_variants\":{\"mappings\":["
                "{\"material\":0,\"variants\":[0]},{\"material\":1,\"variants\":[1]}]}}}]}],"
                "\"materials\":[{\"name\":\"WarmMat\",\"pbrMetallicRoughness\":{\"baseColorTexture\":{\"index\":0}}},"
                "{\"name\":\"CoolMat\",\"pbrMetallicRoughness\":{\"baseColorFactor\":[0.2,0.5,0.9,1.0]}}],"
                "\"textures\":[{\"source\":0}],\"images\":[{\"uri\":\"素材/色%20♻.png\"}],"
                "\"buffers\":[{\"uri\":\"Box❤Pair.bin\",\"byteLength\":60}],"
                "\"bufferViews\":[{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36},"
                "{\"buffer\":0,\"byteOffset\":36,\"byteLength\":24}],"
                "\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\","
                "\"min\":[0,0,0],\"max\":[1,1,0]},{\"bufferView\":1,\"componentType\":5126,\"count\":3,\"type\":\"VEC2\"}]}";
            char header[160];
            snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Type: model/gltf+json\r\n"
                "Content-Length: %zu\r\nConnection: close\r\n\r\n", sizeof(gltf_json) - 1U);
            reply(client, header);
            reply_bytes(client, gltf_json, sizeof(gltf_json) - 1U);
        } else if (strncmp(request, "GET /gltf/BoxPair/glTF/Box%E2%9D%A4Pair.bin ",
                       sizeof("GET /gltf/BoxPair/glTF/Box%E2%9D%A4Pair.bin ") - 1) == 0) {
            static const float verts[15] = {
                0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f,
                0.f, 0.f, 1.f, 0.f, 0.f, 1.f,
            };
            char header[160];
            snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                "Content-Length: %zu\r\nConnection: close\r\n\r\n", sizeof(verts));
            reply(client, header);
            reply_bytes(client, (const char *)verts, sizeof(verts));
        } else if (strncmp(request, "GET /gltf/BoxPair/glTF/%E7%B4%A0%E6%9D%90/%E8%89%B2%20%E2%99%BB.png ",
                       sizeof("GET /gltf/BoxPair/glTF/%E7%B4%A0%E6%9D%90/%E8%89%B2%20%E2%99%BB.png ") - 1) == 0) {
            static const unsigned char png[] = {
                0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
                0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
                0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xde, 0x00, 0x00, 0x00,
                0x0c, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x70, 0x74, 0x72, 0x06,
                0x00, 0x01, 0x8e, 0x00, 0xc7, 0xa2, 0x27, 0xb5, 0xb9, 0x00, 0x00, 0x00,
                0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
            };
            char header[160];
            snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\n"
                "Content-Length: %zu\r\nConnection: close\r\n\r\n", sizeof(png));
            reply(client, header);
            reply_bytes(client, (const char *)png, sizeof(png));
        } else if (strncmp(request, "GET /gltf/BoxPair/glTF-Binary/BoxPair.glb ",
                       sizeof("GET /gltf/BoxPair/glTF-Binary/BoxPair.glb ") - 1) == 0) {
            static const char json[] =
                "{\"asset\":{\"version\":\"2.0\"},\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"mesh\":0}],"
                "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0}}]}],"
                "\"buffers\":[{\"byteLength\":36}],\"bufferViews\":[{\"buffer\":0,\"byteLength\":36}],"
                "\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\","
                "\"min\":[0,0,0],\"max\":[1,1,0]}]}";
            static const float bin[9] = {0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f};
            const uint32_t raw_json = (uint32_t)(sizeof(json) - 1U);
            const uint32_t pad_json = (raw_json + 3U) & ~3U;
            const uint32_t bin_len = (uint32_t)sizeof(bin);
            const uint32_t total = 12U + 8U + pad_json + 8U + bin_len;
            unsigned char glb[512];
            memcpy(glb + 0, "glTF", 4U);
            const uint32_t header_words[2] = {2U, total};
            memcpy(glb + 4, header_words, 8U);
            memcpy(glb + 12, &pad_json, 4U);
            memcpy(glb + 16, "JSON", 4U);
            memcpy(glb + 20, json, raw_json);
            memset(glb + 20 + raw_json, ' ', pad_json - raw_json);
            memcpy(glb + 20 + pad_json, &bin_len, 4U);
            memcpy(glb + 24 + pad_json, "BIN\0", 4U);
            memcpy(glb + 28 + pad_json, bin, bin_len);
            char header[160];
            snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Type: model/gltf-binary\r\n"
                "Content-Length: %u\r\nConnection: close\r\n\r\n", total);
            reply(client, header);
            reply_bytes(client, (const char *)glb, total);
        } else if (strncmp(request, "GET /gltf/unsupported.gltf ",
                       sizeof("GET /gltf/unsupported.gltf ") - 1) == 0) {
            static const char bad[] =
                "{\"asset\":{\"version\":\"2.0\"},"
                "\"extensionsUsed\":[\"EXT_unknown_required\"],"
                "\"extensionsRequired\":[\"EXT_unknown_required\"]}";
            char header[160];
            snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Type: model/gltf+json\r\n"
                "Content-Length: %zu\r\nConnection: close\r\n\r\n", sizeof(bad) - 1U);
            reply(client, header);
            reply_bytes(client, bad, sizeof(bad) - 1U);
        } else if (strncmp(request, "GET /textures/BlueRockFishPatch.jpg?format=raw ",
                       sizeof("GET /textures/BlueRockFishPatch.jpg?format=raw ") - 1) == 0) {
            reply(client, "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: 4\r\n"
                "Connection: close\r\n\r\njpeg");
        } else {
            reply(client, "HTTP/1.1 404 Not Found\r\nContent-Length: 7\r\nConnection: close\r\n\r\nmissing");
        }
        close_socket(client);
    }
    return 0;
}

static inline bool server_open(server *local)
{
    atomic_init(&local->requests, 0);
#ifdef _WIN32
    WSADATA winsock;
    if (WSAStartup(MAKEWORD(2, 2), &winsock) != 0) {
        return false;
    }
#endif
    local->listener = socket(AF_INET, SOCK_STREAM, 0);
    if (local->listener != INVALID_SOCKET) {
        struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        socklen_t size = sizeof(address);
        if (bind(local->listener, (struct sockaddr *)&address, sizeof(address)) == 0 &&
            getsockname(local->listener, (struct sockaddr *)&address, &size) == 0 &&
            listen(local->listener, 8) == 0) {
            local->port = ntohs(address.sin_port);
            if (thrd_create(&local->worker, serve, local) == thrd_success) {
                return true;
            }
        }
        close_socket(local->listener);
    }
#ifdef _WIN32
    WSACleanup();
#endif
    return false;
}

static inline void server_close(server *local)
{
#ifdef _WIN32
    close_socket(local->listener);
    thrd_join(local->worker, NULL);
    WSACleanup();
#else
    shutdown(local->listener, SHUT_RDWR);
    thrd_join(local->worker, NULL);
    close_socket(local->listener);
#endif
}

#endif
