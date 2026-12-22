# open-net client (vendored)

`psnr.c` and `psnr.h` come from the C client in `client/` of
[undecuple/open-net](https://github.com/undecuple/open-net) at the v0.18.1 tag,
commit [`900f64d7465ce44ec00dfc189dbe22092f4e5dda`](https://github.com/undecuple/open-net/tree/900f64d7465ce44ec00dfc189dbe22092f4e5dda/client).
open-net began as a fork of [sp00nznet/psnr](https://github.com/sp00nznet/psnr)
and speaks the same protocol; its repository also holds the server, the
protocol reference (`docs/api.md`) and the integration guide
(`docs/integrating.md`). ps3recomp keeps the short name psnr for it: this
folder, `np_psnr.c` and `PSNR_SERVER`. Change the client there first, then copy
it here and apply the local change below again.

Local change (only this one):

- `psnr.c` includes `../host_socket_send.h` after its socket headers and passes
  `PS3_NET_HOST_SEND_FLAGS` to both `send()` calls (the request writes in
  `send_all` and the relay stream setup in `stream_transfer`), so a send to a
  closed connection is an error, not SIGPIPE (`tools/test_socket_sigpipe.py`).
  The header's remark that the client sends with plain `send()` does not apply
  to this copy.

`libs/network/np_psnr.c` owns the connection. The sceNp modules (Matching2
rooms today) send through it, and it is pumped from `cellSysutilCheckCallback`,
so replies and pushes become guest callbacks on the thread the title polls from.

## Licence

open-net's server is AGPL-3.0-or-later, but its C client (`client/`) is under
the MIT licence below (open-net's `client/LICENSE`); the `SPDX-License-Identifier`
line in `psnr.c` and `psnr.h` refers to this text:

```
MIT License

Copyright (c) 2026 sp00nz
Copyright (c) 2026 undecuple

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
