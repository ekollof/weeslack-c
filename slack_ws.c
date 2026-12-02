#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>
#include <errno.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <openssl/ssl.h>
#include <openssl/opensslv.h>
#include <openssl/err.h>
#include <openssl/bio.h>
#include <openssl/rand.h>
#include <openssl/x509v3.h>

#include "weeslack.h"
#include "slack_ws.h"
#include "slack_http.h"
#include "slack_event.h"

enum {
    SLACK_WS_MAX_FRAME = (1 << 20) * 2,   /* 2MB single frame cap */
    SLACK_WS_MAX_HEADER = 32 * 1024,      /* 32KB HTTP handshake cap */
    SLACK_WS_MAX_BUFFER = 16 * 1024 * 1024, /* 16MB total buffered cap */
    SLACK_WS_MAX_FRAG = 8 * 1024 * 1024,  /* 8MB fragmented message cap */
};

static_assert(SLACK_WS_MAX_FRAME <= SLACK_WS_MAX_BUFFER,
              "frame cap must fit in buffer cap");
static_assert(SLACK_WS_MAX_FRAG <= SLACK_WS_MAX_BUFFER,
              "frag cap must fit in buffer cap");

struct t_slack_ws *slack_ws_list = NULL;

static SSL_CTX *g_ssl_ctx = NULL;

/* Parse wss://host[:port]/path from a Slack RTM URL. Returns 0 on success. */
static int
slack_ws_parse_url(const char *url, char *host, size_t host_size,
                   char *path, size_t path_size, int *port)
{
    const char *p;
    const char *slash;
    const char *colon;
    size_t host_len;

    if (!url || !host || !path || !port)
        return -1;

    host[0] = '\0';
    path[0] = '\0';
    *port = 443;

    if (strncmp(url, "wss://", 6) == 0)
    {
        p = url + 6;
        *port = 443;
    }
    else if (strncmp(url, "ws://", 5) == 0)
    {
        p = url + 5;
        *port = 80;
    }
    else
    {
        return -1;
    }

    slash = strchr(p, '/');
    if (!slash)
        return -1;

    host_len = (size_t)(slash - p);
    if (host_len == 0 || host_len >= host_size)
        return -1;

    /* host may be host:port — bracket-aware for IPv6 [::1]:443 */
    if (p[0] == '[')
    {
        const char *end = memchr(p, ']', host_len);
        if (!end)
            return -1;
        {
            size_t hlen = (size_t)(end - p) + 1; /* include brackets */
            if (hlen >= host_size)
                return -1;
            memcpy(host, p, hlen);
            host[hlen] = '\0';
        }
        if ((size_t)(end - p) + 1 < host_len && end[1] == ':')
        {
            char *e = NULL;
            long pv = strtol(end + 2, &e, 10);
            if (e && *e == '\0' && pv >= 1 && pv <= 65535)
                *port = (int)pv;
            else
                return -1;
        }
    }
    else
    {
        colon = memchr(p, ':', host_len);
        /* reject ambiguous bare IPv6 (multiple colons, no brackets) */
        if (colon && memchr(colon + 1, ':', (size_t)((p + host_len) - (colon + 1))))
            return -1;
        if (colon)
        {
            size_t hlen = (size_t)(colon - p);
            if (hlen == 0 || hlen >= host_size)
                return -1;
            memcpy(host, p, hlen);
            host[hlen] = '\0';
            {
                char *e = NULL;
                long pv = strtol(colon + 1, &e, 10);
                if (!e || *e != '\0' || pv < 1 || pv > 65535)
                    return -1;
                *port = (int)pv;
            }
        }
        else
        {
            memcpy(host, p, host_len);
            host[host_len] = '\0';
        }
    }

    if (strlen(slash) >= path_size)
        return -1;
    snprintf(path, path_size, "%s", slash);
    return 0;
}

struct t_slack_ws *
slack_ws_new(struct t_weeslack_workspace *workspace)
{
    struct t_slack_ws *ws;

    ws = calloc(1, sizeof(struct t_slack_ws));
    if (!ws)
        return NULL;

    ws->workspace = workspace;
    ws->fd = -1;
    ws->connected = 0;
    ws->connecting = 0;
    ws->tls_handshake_done = 0;
    ws->handshake_done = 0;
    ws->ping_interval = 30000;
    ws->reconnect_delay = 1;
    ws->max_reconnect_delay = 60;
    ws->ssl = NULL;
    ws->ssl_ctx = NULL;
    ws->recv_buffer = NULL;
    ws->recv_buffer_len = 0;

    ws->next = slack_ws_list;
    ws->prev = NULL;
    if (slack_ws_list)
        slack_ws_list->prev = ws;
    slack_ws_list = ws;
    ws->use_tls = 1;

    return ws;
}

void
slack_ws_free(struct t_slack_ws *ws)
{
    if (!ws)
        return;

    slack_ws_disconnect(ws);

    if (ws->prev)
        ws->prev->next = ws->next;
    else
        slack_ws_list = ws->next;

    if (ws->next)
        ws->next->prev = ws->prev;

    free(ws->recv_buffer);
    free(ws->frag_buffer);
    free(ws);
}

struct t_slack_ws_write
{
    unsigned char *data;
    size_t len;
    size_t offset;
    struct t_slack_ws_write *next;
};

/* Keep each TLS write buffer unchanged across WANT_READ/WANT_WRITE retries. */
static int
slack_ws_flush_writes(struct t_slack_ws *ws)
{
    while (ws->write_head)
    {
        struct t_slack_ws_write *item = ws->write_head;
        ssize_t n;
        if (ws->ssl)
        {
            n = SSL_write(ws->ssl, item->data + item->offset,
                          (int)(item->len - item->offset));
            if (n <= 0)
            {
                int error = SSL_get_error(ws->ssl, (int)n);
                if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
                    return 0;
                return -1;
            }
        }
        else
        {
            n = send(ws->fd, item->data + item->offset,
                     item->len - item->offset, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                return 0;
            if (n <= 0)
                return -1;
        }
        item->offset += (size_t)n;
        ws->write_bytes -= (size_t)n;
        if (item->offset == item->len)
        {
            ws->write_head = item->next;
            if (!ws->write_head)
                ws->write_tail = NULL;
            free(item->data);
            free(item);
        }
    }
    return 0;
}

static int
slack_ws_send_raw(struct t_slack_ws *ws, const void *data, size_t len)
{
    struct t_slack_ws_write *item;
    if (!ws || !data || ws->fd < 0)
        return -1;
    if (len == 0)
        return 0;
    if (len > SLACK_WS_MAX_BUFFER || ws->write_bytes > SLACK_WS_MAX_BUFFER - len)
        return -1;
    item = calloc(1, sizeof(*item));
    if (!item)
        return -1;
    item->data = calloc(len, 1);
    if (!item->data)
    {
        free(item);
        return -1;
    }
    memcpy(item->data, data, len);
    item->len = len;
    if (ws->write_tail)
        ws->write_tail->next = item;
    else
        ws->write_head = item;
    ws->write_tail = item;
    ws->write_bytes += len;
    if (slack_ws_flush_writes(ws) != 0)
    {
        slack_ws_reconnect(ws);
        return -1;
    }
    return 0;
}

/* RFC 6455: client-to-server frames MUST be masked. */
static int
slack_ws_send_frame(struct t_slack_ws *ws, unsigned char opcode,
                    const void *payload, size_t len)
{
    unsigned char header[14];
    unsigned char mask[4];
    size_t header_len;
    size_t i;
    unsigned char *frame;
    int rc;

    if (!ws || (!ws->ssl && ws->fd < 0) ||
        (len && !payload) || len > SLACK_WS_MAX_FRAME)
        return -1;

    if (RAND_bytes(mask, 4) != 1)
    {
        /* weak fallback if RAND fails */
        mask[0] = 0x12;
        mask[1] = 0x34;
        mask[2] = 0x56;
        mask[3] = 0x78;
    }

    header[0] = (unsigned char)(0x80 | (opcode & 0x0F));
    if (len < 126)
    {
        header[1] = (unsigned char)(0x80 | len);
        header_len = 2;
    }
    else if (len < 65536)
    {
        header[1] = 0x80 | 126;
        header[2] = (unsigned char)((len >> 8) & 0xFF);
        header[3] = (unsigned char)(len & 0xFF);
        header_len = 4;
    }
    else
    {
        header[1] = 0x80 | 127;
        for (i = 0; i < 8; i++)
            header[2 + i] = (unsigned char)((len >> (56 - i * 8)) & 0xFF);
        header_len = 10;
    }

    memcpy(header + header_len, mask, 4);
    header_len += 4;

    /* Queue a complete frame atomically so allocation failure cannot leave
     * a header on the wire without its payload. */
    frame = calloc(header_len + len, 1);
    if (!frame)
        return -1;
    memcpy(frame, header, header_len);
    for (i = 0; i < len; i++)
        frame[header_len + i] = ((const unsigned char *)payload)[i] ^ mask[i % 4];
    rc = slack_ws_send_raw(ws, frame, header_len + len);
    free(frame);
    return rc;
}

static ssize_t
slack_ws_recv_raw(struct t_slack_ws *ws, void *buf, size_t len)
{
    size_t want = len;
    if (!ws || !buf || len == 0)
        return -1;
    if (want > (size_t)0x3fffffff)
        want = (size_t)0x3fffffff;
    if (ws->ssl)
        return SSL_read(ws->ssl, buf, (int)want);
    if (ws->fd < 0)
        return -1;
    return recv(ws->fd, buf, want, 0);
}

static void
slack_ws_handle_frame(struct t_slack_ws *ws, const char *frame, size_t len)
{
    (void) len;

    struct json_object *json;

    /* Raw RTM payload for look.record_events / debug_mode */
    if (frame && frame[0])
    {
        weeslack_record_json(frame);
        weeslack_debug_at(3, "rtm: %.200s%s", frame,
                          strlen(frame) > 200 ? "…" : "");
    }

    json = slack_json_decode(frame);
    if (json)
    {
        slack_event_handle(ws->workspace, json);
        json_object_put(json);
    }
}

/* Parse one or more complete WS frames from ws->recv_buffer. */
static void
slack_ws_consume_frames(struct t_slack_ws *ws)
{
    while (ws->recv_buffer_len >= 2)
    {
        unsigned char *buf = (unsigned char *)ws->recv_buffer;
        unsigned char opcode = buf[0] & 0x0F;
        int fin = (buf[0] & 0x80) != 0;
        size_t payload_offset = 2;
        size_t payload_len = buf[1] & 0x7F;
        int masked = (buf[1] & 0x80) != 0;
        unsigned char mask_key[4] = {0, 0, 0, 0};
        size_t i;

        if (payload_len == 126)
        {
            if (ws->recv_buffer_len < 4)
                return;
            payload_len = ((size_t)buf[2] << 8) | (size_t)buf[3];
            payload_offset = 4;
        }
        else if (payload_len == 127)
        {
            uint64_t wide = 0;
            int j;
            if (ws->recv_buffer_len < 10)
                return;
            /* Reject non-minimal or absurd lengths up front. */
            if (buf[2] & 0x80)
            {
                SLACK_WS_PRINTF(ws->workspace,
                                "%sweeslack: websocket frame too large, reconnecting",
                                weechat_prefix("error"));
                ws->connected = 0;
                slack_ws_reconnect(ws);
                return;
            }
            for (j = 0; j < 8; j++)
                wide = (wide << 8) | (uint64_t)buf[2 + j];
            if (wide > (uint64_t)SLACK_WS_MAX_FRAME)
            {
                SLACK_WS_PRINTF(ws->workspace,
                                "%sweeslack: websocket frame too large, reconnecting",
                                weechat_prefix("error"));
                ws->connected = 0;
                slack_ws_reconnect(ws);
                return;
            }
            payload_len = (size_t)wide;
            payload_offset = 10;
        }

        if (payload_len > (size_t)SLACK_WS_MAX_FRAME)
        {
            SLACK_WS_PRINTF(ws->workspace,
                            "%sweeslack: websocket frame too large, reconnecting",
                            weechat_prefix("error"));
            ws->connected = 0;
            slack_ws_reconnect(ws);
            return;
        }

        if (masked)
        {
            if (ws->recv_buffer_len < payload_offset + 4)
                return;
            memcpy(mask_key, buf + payload_offset, 4);
            payload_offset += 4;
        }

        /* Overflow-safe readiness check. */
        if (payload_len > ws->recv_buffer_len ||
            payload_offset > ws->recv_buffer_len - payload_len)
            return;

        if (opcode == 0x8)
        {
            /* close frame: echo close then reconnect */
            unsigned char code[2] = {0x03, 0xE8};
            size_t echo_len = payload_len >= 2 ? 2 : 0;
            if (echo_len == 2)
                memcpy(code, ws->recv_buffer + payload_offset, 2);
            slack_ws_send_frame(ws, 0x8, echo_len ? code : NULL, echo_len);
            ws->connected = 0;
            slack_ws_reconnect(ws);
            return;
        }

        if (opcode == 0x9)
        {
            /* ping → pong with same payload (unmasked copy) */
            char *tmp = NULL;
            if (payload_len > 0)
            {
                size_t k;
                tmp = malloc(payload_len);
                if (!tmp)
                    return;
                memcpy(tmp, ws->recv_buffer + payload_offset, payload_len);
                if (masked)
                    for (k = 0; k < payload_len; k++)
                        tmp[k] ^= mask_key[k % 4];
            }
            slack_ws_send_frame(ws, 0xA, tmp, payload_len);
            free(tmp);
        }
        else if (opcode == 0xA)
        {
            /* pong — ignore */
        }
        else if (opcode == 0x2)
        {
            /* binary — not used by Slack RTM; drop explicitly */
            weeslack_debug_at(4, "ws: ignoring binary frame (%zu bytes)",
                              payload_len);
        }
        else if (opcode == 0x1 || opcode == 0x0)
        {
            /* text or continuation; reassemble when FIN==0 */
            size_t total = payload_len;
            char *text = NULL;
            if (!fin)
            {
                if (ws->frag_len + payload_len > (size_t)SLACK_WS_MAX_FRAG ||
                    ws->frag_len + payload_len < ws->frag_len)
                {
                    free(ws->frag_buffer);
                    ws->frag_buffer = NULL;
                    ws->frag_len = 0;
                    ws->frag_in_progress = 0;
                    SLACK_WS_PRINTF(ws->workspace,
                                    "%sweeslack: fragmented frame too large, reconnecting",
                                    weechat_prefix("error"));
                    ws->connected = 0;
                    slack_ws_reconnect(ws);
                    return;
                }
                {
                    char *nb = realloc(ws->frag_buffer,
                                       ws->frag_len + payload_len + 1);
                    if (!nb)
                        return;
                    ws->frag_buffer = nb;
                    memcpy(ws->frag_buffer + ws->frag_len,
                           ws->recv_buffer + payload_offset, payload_len);
                    /* Each frame is masked independently from index 0. */
                    if (masked)
                        for (i = 0; i < payload_len; i++)
                            ws->frag_buffer[ws->frag_len + i] ^=
                                mask_key[i % 4];
                    ws->frag_len += payload_len;
                    ws->frag_buffer[ws->frag_len] = '\0';
                    ws->frag_in_progress = 1;
                }
            }
            else
            {
                if (ws->frag_in_progress)
                {
                    if (ws->frag_len + payload_len > (size_t)SLACK_WS_MAX_FRAG)
                    {
                        free(ws->frag_buffer);
                        ws->frag_buffer = NULL;
                        ws->frag_len = 0;
                        ws->frag_in_progress = 0;
                        ws->connected = 0;
                        slack_ws_reconnect(ws);
                        return;
                    }
                    total = ws->frag_len + payload_len;
                    text = malloc(total + 1);
                    if (!text)
                        return;
                    if (ws->frag_len > 0)
                        memcpy(text, ws->frag_buffer, ws->frag_len);
                    memcpy(text + ws->frag_len,
                           ws->recv_buffer + payload_offset, payload_len);
                    if (masked)
                        for (i = 0; i < payload_len; i++)
                            text[ws->frag_len + i] ^= mask_key[i % 4];
                    /* frag_buffer was already unmasked on append */
                    text[total] = '\0';
                    free(ws->frag_buffer);
                    ws->frag_buffer = NULL;
                    ws->frag_len = 0;
                    ws->frag_in_progress = 0;
                }
                else
                {
                    if (opcode == 0x0)
                    {
                        /* stray continuation; drop */
                    }
                    else
                    {
                        text = malloc(payload_len + 1);
                        if (!text)
                            return;
                        memcpy(text, ws->recv_buffer + payload_offset,
                               payload_len);
                        if (masked)
                            for (i = 0; i < payload_len; i++)
                                text[i] ^= mask_key[i % 4];
                        text[payload_len] = '\0';
                    }
                }
                if (text)
                {
                    slack_ws_handle_frame(ws, text, total);
                    free(text);
                }
            }
        }

        /*
         * slack_event_handle can reconnect us synchronously (goodbye,
         * fatal RTM error), which frees recv_buffer via disconnect.
         * Never touch the buffer again in that case.
         */
        if (!ws->recv_buffer || !ws->connected)
            return;

        /* shift remaining bytes */
        {
            size_t frame_total = payload_offset + payload_len;
            if (ws->recv_buffer_len < frame_total)
                return;
            size_t remain = ws->recv_buffer_len - frame_total;
            if (remain > 0)
                memmove(ws->recv_buffer, ws->recv_buffer + frame_total, remain);
            ws->recv_buffer_len = remain;
            if (remain == 0)
            {
                free(ws->recv_buffer);
                ws->recv_buffer = NULL;
            }
        }
    }
}

static void
slack_ws_send_handshake(struct t_slack_ws *ws);

static void
slack_ws_process_handshake(struct t_slack_ws *ws, const char *data, size_t len)
{
    size_t i;

    if (!ws || !data)
        return;
    if (len == 0)
        return;
    /* append to buffer first so multi-packet HTTP responses work */
    {
        size_t new_len = ws->recv_buffer_len + len;
        if (new_len > (size_t)SLACK_WS_MAX_HEADER + 1024)
        {
            SLACK_WS_PRINTF(ws->workspace,
                            "%sweeslack: websocket handshake too large, reconnecting",
                            weechat_prefix("error"));
            ws->connected = 0;
            slack_ws_reconnect(ws);
            return;
        }
        {
            char *new_buf = realloc(ws->recv_buffer, new_len + 1);
            if (!new_buf)
                return;
            ws->recv_buffer = new_buf;
            memcpy(ws->recv_buffer + ws->recv_buffer_len, data, len);
            ws->recv_buffer_len = new_len;
            ws->recv_buffer[new_len] = '\0';
        }
    }

    if (ws->recv_buffer_len > (size_t)SLACK_WS_MAX_HEADER + 1024)
    {
        size_t k;
        int found = 0;
        for (k = 0; k + 3 < ws->recv_buffer_len; k++)
        {
            if (ws->recv_buffer[k] == '\r' && ws->recv_buffer[k + 1] == '\n' &&
                ws->recv_buffer[k + 2] == '\r' && ws->recv_buffer[k + 3] == '\n')
            {
                found = 1;
                break;
            }
        }
        if (!found)
        {
            SLACK_WS_PRINTF(ws->workspace,
                            "%sweeslack: websocket handshake too large, reconnecting",
                            weechat_prefix("error"));
            ws->connected = 0;
            slack_ws_reconnect(ws);
            return;
        }
    }

    for (i = 0; i + 3 < ws->recv_buffer_len; i++)
    {
        if (ws->recv_buffer[i] == '\r' && ws->recv_buffer[i + 1] == '\n' &&
            ws->recv_buffer[i + 2] == '\r' && ws->recv_buffer[i + 3] == '\n')
        {
            /* Accept HTTP/1.0 or HTTP/1.1 101 Switching Protocols */
            if (ws->recv_buffer_len < 12 ||
                (strncmp(ws->recv_buffer, "HTTP/1.1 101", 12) != 0 &&
                 strncmp(ws->recv_buffer, "HTTP/1.0 101", 12) != 0))
            {
                char preview[120];
                size_t plen = ws->recv_buffer_len < 119 ? ws->recv_buffer_len : 119;
                memcpy(preview, ws->recv_buffer, plen);
                preview[plen] = '\0';
                SLACK_WS_PRINTF(ws->workspace,
                                "%sweeslack: websocket handshake rejected: %.80s",
                                weechat_prefix("error"), preview);
                ws->connected = 0;
                slack_ws_reconnect(ws);
                return;
            }

            ws->handshake_done = 1;

            {
                size_t remaining = ws->recv_buffer_len - (i + 4);
                if (remaining > 0)
                    memmove(ws->recv_buffer, ws->recv_buffer + i + 4, remaining);
                ws->recv_buffer_len = remaining;
                if (remaining == 0)
                {
                    free(ws->recv_buffer);
                    ws->recv_buffer = NULL;
                }
                else
                {
                    if (remaining > (size_t)SLACK_WS_MAX_BUFFER)
                    {
                        free(ws->recv_buffer);
                        ws->recv_buffer = NULL;
                        ws->recv_buffer_len = 0;
                        ws->connected = 0;
                        slack_ws_reconnect(ws);
                        return;
                    }
                    ws->recv_buffer[remaining] = '\0';
                    slack_ws_consume_frames(ws);
                }
            }
            return;
        }
    }
}

static int
slack_ws_read_cb(const void *pointer, void *data, int fd)
{
    (void) data;
    (void) fd;

    struct t_slack_ws *ws = (struct t_slack_ws *)pointer;
    char buf[8192];
    ssize_t n;

    if (!ws || !ws->connected)
        return WEECHAT_RC_OK;

    if (!ws->tls_handshake_done)
    {
        int rc;
        if (!ws->ssl)
        {
            ws->connected = 0;
            slack_ws_reconnect(ws);
            return WEECHAT_RC_OK;
        }
        rc = SSL_do_handshake(ws->ssl);
        if (rc != 1)
        {
            int ssl_err = SSL_get_error(ws->ssl, rc);
            if (ssl_err == SSL_ERROR_WANT_READ || ssl_err == SSL_ERROR_WANT_WRITE)
                return WEECHAT_RC_OK;

            SLACK_WS_PRINTF(ws->workspace,
                            "%sweeslack: TLS handshake failed for %s (ssl_err=%d)",
                            weechat_prefix("error"),
                            ws->workspace ? ws->workspace->name : "?",
                            ssl_err);
            ws->connected = 0;
            slack_ws_reconnect(ws);
            return WEECHAT_RC_OK;
        }

        if (ws->use_tls)
        {
            long vr = SSL_get_verify_result(ws->ssl);
            if (vr != X509_V_OK)
            {
                SLACK_WS_PRINTF(ws->workspace,
                                "%sweeslack: TLS certificate verify failed for %s: %s",
                                weechat_prefix("error"),
                                ws->workspace ? ws->workspace->name : "?",
                                X509_verify_cert_error_string(vr));
                ws->connected = 0;
                slack_ws_reconnect(ws);
                return WEECHAT_RC_OK;
            }
        }

        ws->tls_handshake_done = 1;
        SLACK_WS_PRINTF(ws->workspace, "%sweeslack: TLS handshake complete for %s",
                        weechat_prefix("network"),
                        ws->workspace ? ws->workspace->name : "?");

        slack_ws_send_handshake(ws);
        return WEECHAT_RC_OK;
    }

    if (slack_ws_flush_writes(ws) != 0)
    {
        slack_ws_reconnect(ws);
        return WEECHAT_RC_OK;
    }
    if (ws->write_head)
        return WEECHAT_RC_OK;

    n = slack_ws_recv_raw(ws, buf, sizeof(buf));
    if (n <= 0)
    {
        int ssl_err = ws->ssl ? SSL_get_error(ws->ssl, (int)n) : 0;
        if (ws->ssl && (ssl_err == SSL_ERROR_WANT_READ ||
                        ssl_err == SSL_ERROR_WANT_WRITE))
            return WEECHAT_RC_OK;

        SLACK_WS_PRINTF(ws->workspace, "%sweeslack: connection lost to %s",
                        weechat_prefix("error"),
                        (ws->workspace && ws->workspace->name) ?
                            ws->workspace->name : "?");
        ws->connected = 0;
        slack_ws_reconnect(ws);
        return WEECHAT_RC_OK;
    }

    if (!ws->handshake_done)
    {
        slack_ws_process_handshake(ws, buf, (size_t)n);
        if (ws->handshake_done)
        {
            SLACK_WS_PRINTF(ws->workspace,
                            "%sweeslack: websocket handshake complete for %s",
                            weechat_prefix("network"), ws->workspace->name);
        }
        return WEECHAT_RC_OK;
    }

    /* append application data and parse frames */
    {
        size_t new_len = ws->recv_buffer_len + (size_t)n;
        if (new_len > (size_t)SLACK_WS_MAX_BUFFER)
        {
            SLACK_WS_PRINTF(ws->workspace,
                            "%sweeslack: websocket buffer overflow, reconnecting",
                            weechat_prefix("error"));
            ws->connected = 0;
            slack_ws_reconnect(ws);
            return WEECHAT_RC_OK;
        }
        {
            char *new_buf = realloc(ws->recv_buffer, new_len + 1);
            if (!new_buf)
                return WEECHAT_RC_OK;
            ws->recv_buffer = new_buf;
            memcpy(ws->recv_buffer + ws->recv_buffer_len, buf, (size_t)n);
            ws->recv_buffer_len = new_len;
            ws->recv_buffer[new_len] = '\0';
            slack_ws_consume_frames(ws);
        }
    }

    return WEECHAT_RC_OK;
}

static int
slack_ws_ping_cb(const void *pointer, void *data,
                 int remaining_calls)
{
    (void) data;
    (void) remaining_calls;

    struct t_slack_ws *ws = (struct t_slack_ws *)pointer;

    if (!ws || !ws->connected || !ws->handshake_done)
        return WEECHAT_RC_OK;

    slack_ws_send_frame(ws, 0x9, NULL, 0);

    return WEECHAT_RC_OK;
}

static int
slack_ws_reconnect_cb(const void *pointer, void *data,
                      int remaining_calls)
{
    (void) data;
    (void) remaining_calls;

    struct t_slack_ws *ws = (struct t_slack_ws *)pointer;

    if (!ws)
        return WEECHAT_RC_OK;

    ws->hook_reconnect = NULL;

    /*
     * RTM WebSocket URLs from rtm.connect expire quickly. Always re-issue
     * rtm.connect for a fresh URL instead of reusing workspace->ws_url.
     */
    if (ws->workspace)
    {
        if (ws->workspace->token && ws->workspace->token[0])
            slack_event_rtm_reconnect(ws->workspace);
        else if (ws->workspace->ws_url)
            slack_ws_connect(ws, ws->workspace->ws_url);
    }

    return WEECHAT_RC_OK;
}

static void
slack_ws_send_handshake(struct t_slack_ws *ws)
{
    char host[256];
    char path[1024];
    int port;
    char handshake[2048];
    int hlen;

    if (!ws || !ws->workspace || !ws->workspace->ws_url)
        return;

    if (slack_ws_parse_url(ws->workspace->ws_url, host, sizeof(host),
                           path, sizeof(path), &port) != 0)
    {
        SLACK_WS_PRINTF(ws->workspace,
                        "%sweeslack: invalid websocket URL",
                        weechat_prefix("error"));
        return;
    }

    /* Fixed test key is fine for Slack; server does not validate challenge. */
    if (port == 443 || port == 80)
    {
        hlen = snprintf(handshake, sizeof(handshake),
                        "GET %s HTTP/1.1\r\n"
                        "Host: %s\r\n"
                        "Upgrade: websocket\r\n"
                        "Connection: Upgrade\r\n"
                        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                        "Sec-WebSocket-Version: 13\r\n"
                        "\r\n", path, host);
    }
    else
    {
        hlen = snprintf(handshake, sizeof(handshake),
                        "GET %s HTTP/1.1\r\n"
                        "Host: %s:%d\r\n"
                        "Upgrade: websocket\r\n"
                        "Connection: Upgrade\r\n"
                        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                        "Sec-WebSocket-Version: 13\r\n"
                        "\r\n", path, host, port);
    }
    if (hlen < 0 || (size_t)hlen >= sizeof(handshake))
        return;
    slack_ws_send_raw(ws, handshake, strlen(handshake));
}

static int
slack_ws_connect_cb(const void *pointer, void *data,
                    int status, int gnutls_rc, int sock,
                    const char *error, const char *ip_address)
{
    (void) data;
    (void) gnutls_rc;
    (void) ip_address;

    struct t_slack_ws *ws = (struct t_slack_ws *)pointer;
    char host[256];
    char path[1024];
    int port;

    if (!ws)
        return WEECHAT_RC_OK;

    ws->connecting = 0;

    if (status == WEECHAT_HOOK_CONNECT_OK)
    {
        int use_tls;
        ws->fd = sock;
        ws->reconnect_delay = 1;

        if (!ws->workspace || !ws->workspace->ws_url)
        {
            close(sock);
            ws->fd = -1;
            return WEECHAT_RC_OK;
        }
        if (slack_ws_parse_url(ws->workspace->ws_url, host, sizeof(host),
                               path, sizeof(path), &port) != 0)
        {
            close(sock);
            ws->fd = -1;
            return WEECHAT_RC_OK;
        }
        use_tls = (strncmp(ws->workspace->ws_url, "wss://", 6) == 0);
        ws->use_tls = use_tls;

        if (use_tls)
        {
            if (!g_ssl_ctx)
            {
                g_ssl_ctx = SSL_CTX_new(TLS_client_method());
                if (!g_ssl_ctx)
                {
                    SLACK_WS_PRINTF(ws->workspace, "%sweeslack: OpenSSL context failed",
                                    weechat_prefix("error"));
                    close(sock);
                    ws->fd = -1;
                    slack_ws_reconnect(ws);
                    return WEECHAT_RC_OK;
                }
                SSL_CTX_set_default_verify_paths(g_ssl_ctx);
                SSL_CTX_set_verify(g_ssl_ctx, SSL_VERIFY_PEER, NULL);
            }

            ws->ssl = SSL_new(g_ssl_ctx);
            if (!ws->ssl)
            {
                SLACK_WS_PRINTF(ws->workspace, "%sweeslack: OpenSSL SSL_new failed",
                                weechat_prefix("error"));
                close(sock);
                ws->fd = -1;
                slack_ws_reconnect(ws);
                return WEECHAT_RC_OK;
            }

            SSL_set_fd(ws->ssl, sock);
            SSL_set_connect_state(ws->ssl);

            /* SNI + hostname verification for Slack hosts.
               OpenSSL 4.0 deprecates SSL_set1_host in favour of the split
               DNS/IP APIs. LibreSSL (and pre-1.1.0 OpenSSL) only provide
               SSL_set1_host, so keep that path where the new APIs are
               unavailable. OpenSSL >= 1.1.0 (incl. 3.x and 4.x) has both. */
            {
                char verify_host[256];
                size_t vlen = strlen(host);
#if !defined(LIBRESSL_VERSION_NUMBER) && !defined(OPENSSL_IS_BORINGSSL) && \
    !defined(OPENSSL_IS_AWSLC) && \
    (defined(OPENSSL_VERSION_MAJOR) || \
     (defined(OPENSSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER >= 0x10100000L))
                unsigned char ipbuf[16];
                int is_ip;
#endif
                /* strip brackets for verification */
                if (vlen >= 2 && host[0] == '[' && host[vlen - 1] == ']')
                {
                    if (vlen - 2 < sizeof(verify_host))
                    {
                        memcpy(verify_host, host + 1, vlen - 2);
                        verify_host[vlen - 2] = '\0';
                    }
                    else
                    {
                        snprintf(verify_host, sizeof(verify_host), "%s", host);
                    }
                }
                else
                {
                    snprintf(verify_host, sizeof(verify_host), "%s", host);
                }
#if !defined(LIBRESSL_VERSION_NUMBER) && !defined(OPENSSL_IS_BORINGSSL) && \
    !defined(OPENSSL_IS_AWSLC) && \
    (defined(OPENSSL_VERSION_MAJOR) || \
     (defined(OPENSSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER >= 0x10100000L))
                is_ip = (inet_pton(AF_INET, verify_host, ipbuf) == 1 ||
                         inet_pton(AF_INET6, verify_host, ipbuf) == 1);
                if (is_ip)
                {
                    /* SNI is DNS-only; skip it for IP literals */
                    if (!SSL_set1_ipaddr(ws->ssl, verify_host))
                    {
                        SLACK_WS_PRINTF(ws->workspace,
                                        "%sweeslack: SSL_set1_ipaddr failed for %s",
                                        weechat_prefix("error"), verify_host);
                    }
                }
                else
                {
                    SSL_set_tlsext_host_name(ws->ssl, verify_host);
                    if (!SSL_set1_dnsname(ws->ssl, verify_host))
                    {
                        SLACK_WS_PRINTF(ws->workspace,
                                        "%sweeslack: SSL_set1_dnsname failed for %s",
                                        weechat_prefix("error"), verify_host);
                    }
                }
#else
                SSL_set_tlsext_host_name(ws->ssl, verify_host);
                SSL_set1_host(ws->ssl, verify_host);
                {
                    X509_VERIFY_PARAM *pm = SSL_get0_param(ws->ssl);
                    if (pm)
                        X509_VERIFY_PARAM_set1_host(pm, verify_host, 0);
                }
#endif
            }
            ws->tls_handshake_done = 0;
        }
        else
        {
            ws->ssl = NULL;
            ws->tls_handshake_done = 1;
        }

        ws->connected = 1;
        ws->handshake_done = 0;
        free(ws->recv_buffer);
        ws->recv_buffer = NULL;
        ws->recv_buffer_len = 0;
        free(ws->frag_buffer);
        ws->frag_buffer = NULL;
        ws->frag_len = 0;
        ws->frag_in_progress = 0;

        ws->hook_fd = weechat_hook_fd(sock, 1, 1, 0,
                                       &slack_ws_read_cb, ws, NULL);

        ws->hook_ping = weechat_hook_timer(
            ws->ping_interval, 0, 0,
            &slack_ws_ping_cb, ws, NULL);

        if (use_tls)
        {
            SLACK_WS_PRINTF(ws->workspace, "%sweeslack: TCP connected to %s, starting TLS...",
                            weechat_prefix("network"),
                            ws->workspace ? ws->workspace->name : "?");

            /* Kick TLS if it can progress immediately */
            {
                int rc = SSL_do_handshake(ws->ssl);
                if (rc == 1)
                {
                    long vr = SSL_get_verify_result(ws->ssl);
                    if (vr != X509_V_OK)
                    {
                        SLACK_WS_PRINTF(ws->workspace,
                                        "%sweeslack: TLS certificate verify failed: %s",
                                        weechat_prefix("error"),
                                        X509_verify_cert_error_string(vr));
                        ws->connected = 0;
                        slack_ws_reconnect(ws);
                    }
                    else
                    {
                        ws->tls_handshake_done = 1;
                        SLACK_WS_PRINTF(ws->workspace, "%sweeslack: TLS handshake complete for %s",
                                        weechat_prefix("network"),
                                        ws->workspace ? ws->workspace->name : "?");
                        slack_ws_send_handshake(ws);
                    }
                }
            }
        }
        else
        {
            SLACK_WS_PRINTF(ws->workspace, "%sweeslack: TCP connected to %s, sending handshake...",
                            weechat_prefix("network"),
                            ws->workspace ? ws->workspace->name : "?");
            slack_ws_send_handshake(ws);
        }
    }
    else
    {
        SLACK_WS_PRINTF(ws->workspace, "%sweeslack: failed to connect to %s: %s",
                        weechat_prefix("error"),
                        (ws->workspace && ws->workspace->name) ? ws->workspace->name : "?",
                        error ? error : "unknown");
        slack_ws_reconnect(ws);
    }

    return WEECHAT_RC_OK;
}

int
slack_ws_connect(struct t_slack_ws *ws, const char *url)
{
    char host[256];
    char path[1024];
    int port;
    const char *proxy;

    if (!ws || !url || !ws->workspace)
        return WEECHAT_RC_ERROR;
    if (ws->connecting || ws->hook_reconnect)
        return WEECHAT_RC_ERROR;

    if (ws->connected)
        slack_ws_disconnect(ws);

    if (slack_ws_parse_url(url, host, sizeof(host), path, sizeof(path), &port) != 0)
    {
        SLACK_WS_PRINTF(ws->workspace, "%sweeslack: invalid websocket URL",
                        weechat_prefix("error"));
        return WEECHAT_RC_ERROR;
    }

    free(ws->workspace->ws_url);
    ws->workspace->ws_url = strdup(url);
    if (!ws->workspace->ws_url)
        return WEECHAT_RC_ERROR;

    proxy = weechat_config_string(
        weechat_config_get("weechat.network.proxy_curl"));

    ws->connecting = 1;

    /* ipv6=0 prefers IPv4 — avoids multi-second dual-stack stalls on some networks */
    weechat_hook_connect(
        (proxy && proxy[0]) ? proxy : NULL,
        host,
        port,
        0, 0,
        NULL, NULL, 0, NULL, NULL,
        &slack_ws_connect_cb, ws, NULL);

    SLACK_WS_PRINTF(ws->workspace, "%sweeslack: connecting websocket to %s:%d ...",
                    weechat_prefix("network"), host, port);

    return WEECHAT_RC_OK;
}

int
slack_ws_disconnect(struct t_slack_ws *ws)
{
    if (!ws)
        return WEECHAT_RC_ERROR;

    if (ws->hook_fd)
    {
        weechat_unhook(ws->hook_fd);
        ws->hook_fd = NULL;
    }

    if (ws->hook_ping)
    {
        weechat_unhook(ws->hook_ping);
        ws->hook_ping = NULL;
    }

    if (ws->hook_reconnect)
    {
        weechat_unhook(ws->hook_reconnect);
        ws->hook_reconnect = NULL;
    }

    if (ws->ssl)
    {
        SSL_shutdown(ws->ssl);
        SSL_free(ws->ssl);
        ws->ssl = NULL;
    }

    if (ws->fd >= 0)
    {
        close(ws->fd);
        ws->fd = -1;
    }

    ws->connected = 0;
    ws->connecting = 0;
    ws->tls_handshake_done = 0;
    ws->handshake_done = 0;
    while (ws->write_head)
    {
        struct t_slack_ws_write *item = ws->write_head;
        ws->write_head = item->next;
        free(item->data);
        free(item);
    }
    ws->write_tail = NULL;
    ws->write_bytes = 0;
    free(ws->recv_buffer);
    ws->recv_buffer = NULL;
    ws->recv_buffer_len = 0;
    free(ws->frag_buffer);
    ws->frag_buffer = NULL;
    ws->frag_len = 0;
    ws->frag_in_progress = 0;

    return WEECHAT_RC_OK;
}

int
slack_ws_send(struct t_slack_ws *ws, struct json_object *msg)
{
    const char *json_str;
    size_t len;

    if (!ws || !ws->connected || !ws->handshake_done || !msg)
        return WEECHAT_RC_ERROR;

    json_str = json_object_to_json_string(msg);
    len = strlen(json_str);

    if (slack_ws_send_frame(ws, 0x1, json_str, len) != 0)
        return WEECHAT_RC_ERROR;

    return WEECHAT_RC_OK;
}

void
slack_ws_reconnect(struct t_slack_ws *ws)
{
    if (!ws || !ws->workspace || ws->hook_reconnect)
        return;
    /* If a connect is in flight, tear it down first so we never orphan a
     * socket while scheduling a fresh rtm.connect. */
    slack_ws_disconnect(ws);

    SLACK_WS_PRINTF(ws->workspace, "%sweeslack: reconnecting to %s in %ds...",
                    weechat_prefix("network"),
                    ws->workspace->name ? ws->workspace->name : "?",
                    ws->reconnect_delay);

    ws->hook_reconnect = weechat_hook_timer(
        ws->reconnect_delay * 1000, 0, 1,
        &slack_ws_reconnect_cb, ws, NULL);

    ws->reconnect_delay *= 2;
    if (ws->reconnect_delay > ws->max_reconnect_delay)
        ws->reconnect_delay = ws->max_reconnect_delay;
}
