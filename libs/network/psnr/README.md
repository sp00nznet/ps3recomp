# psnr client (vendored)

`psnr.c` and `psnr.h` come from the C client in `client/` of
[undecuple/re-psn](https://github.com/undecuple/re-psn) at the v0.14.0 tag,
commit [`7aa4ef0a618545d9a757ba82921d5625cf808569`](https://github.com/undecuple/re-psn/tree/7aa4ef0a618545d9a757ba82921d5625cf808569/client).
That repository also holds the server they talk to, the protocol reference
(`docs/api.md`) and the integration guide (`docs/integrating.md`). Change them
there first, then copy them here and apply the local changes below again.

Local changes (only these):

- `psnr.c` includes `../host_socket_send.h` and passes
  `PS3_NET_HOST_SEND_FLAGS` to both `send()` calls (the request writes in
  `send_all` and the relay stream setup in `stream_transfer`), so a send to a
  closed connection is an error, not SIGPIPE. The header's remark that the
  client sends with plain `send()` does not apply to this copy.

`libs/network/np_psnr.c` owns the connection. The sceNp modules (Matching2
rooms today) send through it, and it is pumped from `cellSysutilCheckCallback`,
so replies and pushes become guest callbacks on the thread the title polls from.

## Licence

`psnr.c` and `psnr.h` are under the MIT licence of re-psn (their
`SPDX-License-Identifier` line refers to this text):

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
