/*
 * test_np_peer_table - np_psnr's peer table: every member Matching2 reports
 * gets its punches, peers from earlier rooms do not crowd out new ones, and a
 * full table gives the entry of the peer idle longest to the newcomer. A peer
 * heard from, sent to or offering a stream only through the relay is not idle.
 *
 *   clang-cl /I include /Fe:test_np_peer_table.exe libs/network/tests/test_np_peer_table.c ws2_32.lib
 *   cc -std=gnu17 -I include -o test_np_peer_table libs/network/tests/test_np_peer_table.c
 */
#include "../psnr/psnr.c"
#include "../np_psnr.c"

#include <assert.h>
#ifdef _WIN32
#  define sleep_ms(n) Sleep(n)
#else
#  include <unistd.h>
#  define sleep_ms(n) usleep((n) * 1000)
#endif

const char* np_fake_username(void) { return "PS3Player"; }

/* Punches sent, by destination port (each peer has its own). */
static int s_punches[65536];

static int fake_send(const void* buf, uint32_t len, const uint8_t ip[4], uint16_t port)
{
    (void)ip;
    if (len == PSNR_UDP_PUNCH_LEN && ((const uint8_t*)buf)[4] == 0x02) s_punches[port]++;
    return (int)len;
}

static const uint8_t PEER_IP[4] = { 198, 51, 100, 9 };
#define PORT_OF(user) ((uint16_t)(40000 + (user)))

int main(void)
{
    /* A connected client, as psnr_connect would leave it. */
    psnr_client* c = (psnr_client*)calloc(1, sizeof(psnr_client));
    c->user_id = 7;
    c->token = 0x1234567;
    memcpy(c->server_ip, "\x0a\x63\x00\x0a", 4);   /* 10.99.0.10 */
    c->server_port = 36100;
    s_client = c;
    s_user_id = 7;
    np_psnr_set_p2p_sender(fake_send);

    /* A full Matching2 room (16 members, ours among them): the 15 others are
     * all punched. */
    for (uint32_t u = 101; u <= 115; u++) np_psnr_punch(u, PEER_IP, PORT_OF(u));
    nat_tick();
    for (uint32_t u = 101; u <= 115; u++) assert(s_punches[PORT_OF(u)] == 1);

    /* Later rooms with new players, until the table is full: each new player
     * is punched. The first room's players stay idle from here on. */
    sleep_ms(20);
    uint32_t next = 200;
    while (peer_by_user(0)) {
        np_psnr_punch(next, PEER_IP, PORT_OF(next));
        next++;
    }
    nat_tick();
    for (uint32_t u = 200; u < next; u++) assert(s_punches[PORT_OF(u)] == 1);
    assert(15 + (next - 200) == MAX_PEERS);

    /* One more: it is punched, and the peer idle longest (the first room's
     * first member) gives up its entry. Everyone else keeps theirs. */
    np_psnr_punch(next, PEER_IP, PORT_OF(next));
    nat_tick();
    assert(s_punches[PORT_OF(next)] == 1);
    assert(peer_by_user(next) && !peer_by_user(101) && peer_by_user(102));
    for (uint32_t u = 200; u < next; u++) assert(peer_by_user(u));

    /* A ROUTE push for a player not in the table takes an entry the same way. */
    uint32_t routed = next + 1;
    uint8_t route[13] = { 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, PSNR_ROUTE_STREAM_RELAY };
    psnr_put32(route + 8, routed);
    psnr_msg m = { PSNR_ROUTE, 0, route, sizeof(route) };
    assert(nat_push(&m) == 1);
    assert(peer_by_user(routed) && peer_by_user(routed)->relay_stream && !peer_by_user(102));

    /* Two of the first room's players are still in a game with us, through
     * the relay only: 103's datagrams arrive relayed by the server, and the
     * title sends to 104, whose datagrams go through the relay. Neither is
     * idle, so the next two newcomers take the entries of 105 and 106. */
    sleep_ms(20);
    uint8_t relayed[12] = { 'P', 'S', 'N', 'R', 0x03 }, sip[4];
    uint16_t sport;
    uint32_t rlen = sizeof(relayed);
    psnr_put32(relayed + 5, 103);
    memcpy(relayed + 9, "hey", 3);
    psnr_server_addr(c, sip, &sport);
    assert(np_psnr_p2p_filter(relayed, &rlen, sip, &sport) == 0 && rlen == 3 && sport == PORT_OF(103));
    peer_by_user(104)->relay_udp = 1;
    assert(np_psnr_p2p_route("hey", 3, PEER_IP, PORT_OF(104)) == 1);
    np_psnr_punch(routed + 1, PEER_IP, PORT_OF(routed + 1));
    np_psnr_punch(routed + 2, PEER_IP, PORT_OF(routed + 2));
    assert(peer_by_user(103) && peer_by_user(104));
    assert(!peer_by_user(105) && !peer_by_user(106));
    assert(peer_by_user(routed + 1) && peer_by_user(routed + 2));

    /* 107 offers a stream through the relay (no sink here, so it is not
     * accepted): that counts as activity too, so the next newcomer takes
     * 108's entry. */
    sleep_ms(20);
    uint8_t offer[10] = { 0 };
    psnr_put32(offer, 1);
    psnr_put32(offer + 4, 107);
    psnr_msg om = { PSNR_STREAM_OFFER, 0, offer, sizeof(offer) };
    assert(nat_push(&om) == 1);
    np_psnr_punch(routed + 3, PEER_IP, PORT_OF(routed + 3));
    assert(peer_by_user(107) && !peer_by_user(108) && peer_by_user(routed + 3));

    printf("test_np_peer_table: all passed\n");
    return 0;
}
