# Online play (psnr and open-net) and LAN games

A title with a LAN mode of its own needs no server: see
[LAN games](#lan-games). The rest of this page is about matchmaking.

Titles that matchmake through sceNpMatching2 find each other through a psnr
server, a small stand-in for PSN's rooms and leaderboards. Two projects have
one, and both speak the same protocol:

- [sp00nznet/psnr](https://github.com/sp00nznet/psnr), where it started.
- [undecuple/open-net](https://github.com/undecuple/open-net) (formerly
  re-psn), its fork. The C client in `libs/network/psnr/` is open-net's; see
  the README there.

ps3recomp uses the short name psnr for either: that folder, `np_psnr.c` and
`PSNR_SERVER`.

Once players are matched, the title's own traffic goes directly between them
over `sys_net` P2P sockets. A server run with its relay on (`-relay`) can carry
it instead, and `np_psnr.c` decides per peer:

- Datagrams go through the server to a peer that nothing has come from directly
  in the 3 seconds since the first punch to it.
- Streams go through the server to a peer whose ROUTE push from the server says
  so. Both servers set that flag for a player whose probe came from another
  address than the local one it reported, seen from another network; open-net
  also sets it for every player when it runs with `-relay-force`.

An open-net server caps rooms at 16 members by default (`-max-room-members`,
2 to 255). A title that asks for a larger room gets one of the cap's size
rather than a refusal, and sceNpMatching2 reports the size the server gave
(the room's `maxSlot`).

To connect another runtime or title to open-net, see its
[integration guide](https://github.com/undecuple/open-net/blob/v0.18.1/docs/integrating.md).

Offline is still the default. Nothing below changes a title unless it is
set.

The runtime's command line takes two flags, anywhere after the program name:

| Flag | What it does |
|---|---|
| `--psnr host[:port]` | Go online with this server: the same as `PS3_NET_ONLINE=1` plus `PSNR_SERVER`. |
| `--username NAME` | The player's name; wins over `PS3_NP_ONLINE_ID`. |

The name follows PSN's online ID rules: 3-16 letters, digits, `-` or `_`,
starting with a letter. Other characters are dropped, and a name that still
doesn't fit is ignored with a message. With no name set, an online game uses
the OS login name. Offline with no name, nothing changes ("PS3Player").

| Variable | What it does |
|---|---|
| `PS3_NET_ONLINE=1` | Real host sockets (`libs/network/sysNet.c`), and cellNetCtl reports a connection. |
| `PSNR_SERVER=host[:port]` | The psnr server. Port 36100 by default. With `PS3_NET_ONLINE`, the NP manager reports ONLINE. |
| `PS3_NP_ONLINE_ID=name` | The player's name, if `--username` isn't given. It is the console user's name too, which LAN games show. The name also gives the instance its own console identity: the OpenPSID (`sys_ss_get_open_psid`) and MAC are derived from it. Titles tell consoles apart by these, so two instances with the same name count as one player. Offline with no name, both stay at their old fixed values, so offline saves are untouched. |
| `PS3_OPEN_PSID=<32 hex>` | Set the OpenPSID outright instead. |
| `PS3_NET_IP=address` | The network adapter the title is on: the address cellNetCtl reports, the one broadcasts leave by, and on Windows the one its sockets bind. Without it: the adapter with the default route. |
| `PS3_NET_P2P_PORT=n` | The host port this instance's P2P sockets bind, whatever port the title asks for. Default 3658. psnr hands this port to peers. Two instances on one machine need two ports. |
| `PS3_NP_SIGNALING_DELAY_MS=n` | How long after a member joins that signaling reports them "established". Default 1000. |
| `PS3_NET_TRACE=1` | Log every packet sent, and every packet received (not the empty polls). |

## Two players on one machine

```
psnr                                    # or open-net: server/ in either repo; listens on :36100
PS3_NET_P2P_PORT=3658 ./build/simpsons <EBOOT.elf> --psnr 127.0.0.1 --username homer
PS3_NET_P2P_PORT=3659 ./build/simpsons <EBOOT.elf> --psnr 127.0.0.1 --username bart
```

Redirect stderr to a file and the runtime logs every wait (see
`runtime/ps3_log.h`). Two instances doing that crawl to about 1 fps once the
stage starts, and the title drops the peer as "not responding". Set
`PS3_VERBOSE=0` for play; at that setting both hold 40-50 fps.

## LAN games

Some titles find each other by broadcast, without any server. `PS3_NET_ONLINE=1`
on every PC is all they need. If the PCs do not see each other, look at the
address in the log's `PS3_NET_ONLINE` line: with a VPN or virtual machines on the
PC it can be the wrong adapter, and `PS3_NET_IP` names the right one. The
firewall has to let the program receive.

Two copies can play each other on one Windows PC over its loopback addresses. Each
needs a working folder of its own if the title saves there:

```
PS3_NET_ONLINE=1 PS3_NET_IP=127.0.0.1 PS3_NP_ONLINE_ID=homer ./twistedmetal EBOOT.elf
PS3_NET_ONLINE=1 PS3_NET_IP=127.0.0.2 PS3_NP_ONLINE_ID=marge ./twistedmetal EBOOT.elf
```

*Twisted Metal* (2012) plays a match this way: one copy creates a room, the other
finds it in the list and joins, and both cars move in both programs.

## What is implemented

| Module | State |
|---|---|
| sceNpMatching2 | Contexts, one server and one world (both answered locally), and rooms on psnr: search, create/join, leave, kick, room data, room messages. Room, room-message and signaling callbacks are delivered from `cellSysutilCheckCallback`. Signaling reports a member as established as soon as psnr names them. |
| sceNpScore | Title and transaction contexts. Record score, and ranking by range and by NP ID, sync and async, all on psnr leaderboards. |
| sceNpLookup | Profiles are answered locally from the online ID. There is no avatar. |
| cellSysutilAvc2 | Voice chat loads, joins and streams, but carries no audio. |
| sceNp manager | Reports ONLINE when psnr is set, and fires the manager callback once. Tickets, the account region and the network time answer OFFLINE without psnr; with it a ticket request gets a failed GOT_TICKET at once (psnr issues none), and the region (`us`) and the time are local. |
| sys_net | P2P sockets map to plain UDP/TCP on `PS3_NET_P2P_PORT`. There is no vport multiplexing. |
| cellSysutilNpEula | The terms-of-service check answers through its callback on the next sysutil poll: ERROR offline (the terms cannot be fetched), ALREADY_ACCEPTED with `PS3_NET_ONLINE=1` or psnr (as RPCS3). "Show the terms" closes at once. |

## How it was verified

Simpsons Arcade (NPUB30563) was run as two instances on one machine:
- the host creates a match and the other player finds it with Quick Match;
- both appear in each other's online lobby and pick characters;
- the host starts the game, sends its game setup (58 KB, zlib-compressed by
  the title, over a TCP P2P socket), and both instances play Stage 1
  together; one player's moves show on both screens;
- the room goes through psnr, and game traffic runs peer to peer over UDP
  and TCP P2P sockets.

The setup transfer needs ps3recomp#202: the title's zlib is lifted code, and a
lifter bug left its compressor emitting a 10-byte stream.

Offline, with none of the variables set, Simpsons boots, reports NP offline,
shows its "sign in to post scores" notice, and plays Stage 1.

Tests: `libs/network/tests/test_np_matching2.c` covers response relocation,
attribute packing and the room structures a title reads. `test_sys_net.c`
covers sockets over loopback, including a P2P bind and receive, and two P2P
stream sockets sharing the port with the peer seeing that port on accept.

What it took to get the lobby up, each of which a title will hit:
- **RoomMemberDataInternal layout.** userInfo is at +4 and memberId at +56,
  after the NP ID.
- **Signaling timing.** "Established" is deferred until the host has handled
  the join.
- **Update events for the writer.** The member who writes room internal data
  receives the update event too.
- **Distinct console identity.** Each player needs their own OpenPSID; the
  title hashes it into the key each player announces.
- **P2P sockets.** They bind all interfaces. Stream sockets connect to the
  port in sin_vport, and every stream socket shares the P2P port, so a
  connection comes from the port signaling reported. Accept reports that
  port in sin_vport, the way connect takes it: the title matches the
  connection to a room member by it and drops data from anyone else.
- **libnet errors.** A failing call returns `0x80010200 | errno` in-band.

## Why it is shaped this way

- **One thread.** Callbacks run on the title's polling thread, not on a
  Matching2 worker. psnr replies are pumped from `cellSysutilCheckCallback`,
  so every callback runs where titles already expect sysutil callbacks.
  Score's `PollAsync` pumps too, for titles that poll from a worker.
- **Responses are relocatable images.** An SDK response contains pointers into
  itself, and those only mean something once the title picks the buffer in
  `GetEventData`. Each response is built with its pointer fields recorded, then
  patched as it is copied into the title's buffer.
- **Attributes are opaque to the server.** Matching2 bin and int attributes are
  packed into blobs by the client. psnr stores and forwards bytes, and search
  filtering happens client-side on the rooms psnr lists.
