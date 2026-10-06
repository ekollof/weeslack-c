/* Exercise the actual write queue with a stalled socket and scripted TLS. */
#define SSL_write test_ssl_write
#define SSL_get_error test_ssl_get_error
#include "../slack_ws.c"
#include <fcntl.h>
#undef SSL_write
#undef SSL_get_error

static int tls_call;
static const void *retry_pointer;
static int retry_length;
static unsigned char tls_output[64];
static size_t tls_output_len;

int test_ssl_write(SSL *ssl, const void *data, int len)
{
    (void)ssl;
    tls_call++;
    if (tls_call == 1)
    {
        retry_pointer = data;
        retry_length = len;
        return -1;
    }
    if (tls_call == 2)
    {
        assert(data == retry_pointer && len == retry_length);
        memcpy(tls_output + tls_output_len, data, 2);
        tls_output_len += 2;
        return 2;
    }
    if (tls_call == 3)
    {
        retry_pointer = data;
        retry_length = len;
        return -1;
    }
    if (tls_call == 4)
        assert(data == retry_pointer && len == retry_length);
    assert(tls_output_len + (size_t)len <= sizeof(tls_output));
    memcpy(tls_output + tls_output_len, data, (size_t)len);
    tls_output_len += (size_t)len;
    return len;
}

int test_ssl_get_error(const SSL *ssl, int rc)
{
    (void)ssl; (void)rc;
    return tls_call == 1 ? SSL_ERROR_WANT_WRITE : SSL_ERROR_WANT_READ;
}

int main(void)
{
    struct t_slack_ws ws = {0};
    int sockets[2], size = 4096;
    enum { LENGTH = 256 * 1024 };
    unsigned char *input = calloc(LENGTH, 1), *output = calloc(LENGTH, 1);
    size_t received = 0;
    assert(input && output);
    for (size_t i = 0; i < LENGTH; i++)
        input[i] = (unsigned char)(i % 251);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    assert(fcntl(sockets[0], F_SETFL, O_NONBLOCK) == 0);
    assert(fcntl(sockets[1], F_SETFL, O_NONBLOCK) == 0);
    assert(setsockopt(sockets[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0);
    ws.fd = sockets[0];
    assert(slack_ws_send_raw(&ws, input, LENGTH) == 0);
    assert(ws.write_head && ws.write_bytes > 0 && ws.write_bytes < LENGTH);
    for (int attempts = 0; received < LENGTH && attempts < 10000; attempts++)
    {
        ssize_t n = recv(sockets[1], output + received, LENGTH - received, 0);
        if (n > 0)
            received += (size_t)n;
        else
            assert(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
        assert(slack_ws_flush_writes(&ws) == 0);
    }
    assert(received == LENGTH && memcmp(input, output, LENGTH) == 0);
    assert(!ws.write_head && !ws.write_tail && ws.write_bytes == 0);
    close(sockets[0]); close(sockets[1]); free(input); free(output);

    ws.fd = 1;
    ws.ssl = (SSL *)&ws;
    assert(slack_ws_send_raw(&ws, "abcdef", 6) == 0);
    assert(ws.write_bytes == 6);
    assert(slack_ws_send_raw(&ws, "ghij", 4) == 0);
    assert(ws.write_bytes == 8);
    assert(slack_ws_flush_writes(&ws) == 0);
    assert(!ws.write_head && ws.write_bytes == 0);
    assert(tls_output_len == 10 && memcmp(tls_output, "abcdefghij", 10) == 0);
    puts("WebSocket: partial socket writes and TLS retries preserve byte order");
    return 0;
}
