/*
 * test_np_relay_size - np_psnr's relay and datagram size: a payload whose
 * wrapped datagram fits in an IPv4 UDP datagram (65507 bytes) goes to the
 * server, and a larger one fails the send with nothing sent. A relayed
 * datagram the host would not send fails the send with the host's error. The
 * socket is a fake sender that records what goes out.
 *
 *   clang-cl /I include /Fe:test_np_relay_size.exe libs/network/tests/test_np_relay_size.c ws2_32.lib
 *   cc -std=gnu17 -I include -o test_np_relay_size libs/network/tests/test_np_relay_size.c
 */
#include "../psnr/psnr.c"
#include "../np_psnr.c"

#include <assert.h>

const char* np_fake_username(void) { return "PS3Player"; }

static uint32_t s_sent_len;
static int s_nsent;
static int s_refuse;   /* the host refuses the send: -1 with errno EAGAIN */

static int fake_send(const void* buf, uint32_t len, const uint8_t ip[4], uint16_t port)
{
    (void)buf; (void)ip; (void)port;
    if (s_refuse) {
        errno = EAGAIN;
        return -1;
    }
    s_sent_len = len;
    s_nsent++;
    return (int)len;
}

static uint8_t s_payload[65536];

int main(void)
{
    /* A connected client with the relay on, and a peer that never answered
     * its punches: its datagrams go through the relay. */
    psnr_client* c = (psnr_client*)calloc(1, sizeof(psnr_client));
    c->user_id = 7;
    c->token = 0x1234567;
    c->relay = 1;
    memcpy(c->server_ip, "\x0a\x63\x00\x0a", 4);   /* 10.99.0.10 */
    c->server_port = 36100;
    s_client = c;
    s_user_id = 7;
    np_psnr_set_p2p_sender(fake_send);
    const uint8_t sym[4] = { 203, 0, 113, 50 };
    s_peers[0].user = 11;
    memcpy(s_peers[0].ip, sym, 4);
    s_peers[0].port = 50000;
    s_peers[0].relay_udp = 1;

    /* Small and largest payloads fit: 17 bytes of header plus the payload. */
    assert(np_psnr_p2p_route(s_payload, 5, sym, 50000) == 1);
    assert(s_nsent == 1 && s_sent_len == 17 + 5);
    assert(np_psnr_p2p_route(s_payload, 65490, sym, 50000) == 1);
    assert(s_nsent == 2 && s_sent_len == 65507);

    /* One byte more and the wrapped datagram no longer fits: the send fails
     * and nothing goes out. */
    assert(np_psnr_p2p_route(s_payload, 65491, sym, 50000) < 0);
    assert(np_psnr_p2p_route(s_payload, 65507, sym, 50000) < 0);
    assert(s_nsent == 2);

    /* The host refuses the relayed datagram (a full send buffer on a
     * nonblocking socket): the send fails with -2 and the host's error kept,
     * from the stack buffer and from the heap one alike. */
    s_refuse = 1;
    errno = 0;
    assert(np_psnr_p2p_route(s_payload, 5, sym, 50000) == -2 && errno == EAGAIN);
    errno = 0;
    assert(np_psnr_p2p_route(s_payload, 65490, sym, 50000) == -2 && errno == EAGAIN);
    /* Too large is still too large: nothing is tried. */
    assert(np_psnr_p2p_route(s_payload, 65491, sym, 50000) == -1);
    s_refuse = 0;
    assert(s_nsent == 2);

    /* A peer reached directly is not the relay's business, at any size. */
    s_peers[0].relay_udp = 0;
    assert(np_psnr_p2p_route(s_payload, 65507, sym, 50000) == 0);
    assert(s_nsent == 2);

    printf("test_np_relay_size: all passed\n");
    return 0;
}
