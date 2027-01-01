/*
 * test_http_request_headers - cellHttpInitCookie, cellHttpRequestSetHeader and
 * cellHttpRequestGetAllHeaders, and what cellHttpSendRequest does with the
 * request headers a title has set.
 *
 * A loopback listener receives each request. Checked:
 *   - SetHeader adds, then replaces by name (case-insensitive); a name that
 *     contains ':' is refused; CR/LF in a value cannot start a new header line;
 *   - GetAllHeaders answers a size query, then lists the headers;
 *   - a title's own Host and Content-Length are not sent a second time;
 *   - request headers that do not fit the request buffer are dropped, and the
 *     request on the wire stays inside it and ends with the blank line;
 *   - a request body is read from guest memory.
 * The new functions are declared weak so a build without them still runs and
 * reports them missing. POSIX sockets; on Windows it reports SKIP.
 *
 *   cc -std=gnu17 -I include -o test_http_request_headers libs/network/tests/test_http_request_headers.c
 */
#ifdef _WIN32
#include <stdio.h>
int main(void) { puts("SKIP: POSIX sockets only"); return 0; }
#else
#include "../cellHttp.h"
s32 cellHttpInitCookie(void*, u32) __attribute__((weak));
s32 cellHttpRequestSetHeader(CellHttpTransId, const void*) __attribute__((weak));
s32 cellHttpRequestGetAllHeaders(CellHttpTransId, void*, u32*, void*, u32, u32*) __attribute__((weak));
#include "../cellHttp.c"
#include <arpa/inet.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}

static int fails = 0;
#define CHECK(c, ...) do { printf((c) ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); printf("\n"); \
                           if (!(c)) fails++; } while (0)

enum { MEM = 1 << 20, URI = 0x200, CLIENT = 0x300, TRANS = 0x304, U32OUT = 0x308,
       ITEMS = 0x318, REQUIRED = 0x31C, HEADERS = 0x320, HDR = 0x330, POOL = 0x1000, STR = 0x8000 };

static int lfd;
static u16 port;
static CellHttpClientId client;
static u32 s_str = STR;

/* Copy a string into guest memory and return its address. */
static u32 gstr(const char* s)
{
    u32 ea = s_str;
    strcpy((char*)vm_base + ea, s);
    s_str += (u32)strlen(s) + 1;
    return ea;
}

/* A CellHttpHeader { name, value } in guest memory, for cellHttpRequestSetHeader. */
static s32 set_header(CellHttpTransId t, const char* name, const char* value)
{
    vm_write32(HDR, gstr(name));
    vm_write32(HDR + 4, gstr(value));
    return cellHttpRequestSetHeader(t, (const void*)(uintptr_t)HDR);
}

static CellHttpTransId new_trans(void)
{
    vm_write32(URI + 0, 0x100); vm_write32(URI + 4, 0x110); vm_write32(URI + 8, 0);
    vm_write32(URI + 12, 0);    vm_write32(URI + 16, 0x140); vm_write32(URI + 20, port);
    vm_write32(URI + 24, 0);
    if (cellHttpCreateTransaction((CellHttpTransId*)(uintptr_t)TRANS, client,
                                  (const char*)(uintptr_t)0x180, (const CellHttpUri*)(uintptr_t)URI) != CELL_OK)
        return (CellHttpTransId)-1;
    return vm_read32(TRANS);
}

/* Send the transaction's request, with size bytes of body at guest address body, and return what the listener
 * read up to the end of that body. */
static size_t send_and_read(CellHttpTransId t, u32 body, u32 size, char* out, size_t cap)
{
    size_t n = 0;
    out[0] = 0;
    if (cellHttpSendRequest(t, (const void*)(uintptr_t)body, size, (u32*)(uintptr_t)U32OUT) != CELL_OK) return 0;
    int cfd = accept(lfd, NULL, NULL);
    while (cfd >= 0 && n < cap - 1) {
        ssize_t r = recv(cfd, out + n, cap - 1 - n, 0);
        if (r <= 0) break;
        n += (size_t)r; out[n] = 0;
        const char* end = strstr(out, "\r\n\r\n");
        if (end && out + n >= end + 4 + size) break;
    }
    if (cfd >= 0) close(cfd);
    return n;
}

static int count_lines(const char* req, const char* prefix)
{
    int n = 0;
    size_t pl = strlen(prefix);
    for (const char* p = req; p && *p; ) {
        if (strncasecmp(p, prefix, pl) == 0) n++;
        p = strstr(p, "\r\n");
        if (p) p += 2;
    }
    return n;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    vm_base = calloc(1, MEM);
    ppu_vm_size = MEM;
    strcpy((char*)vm_base + 0x100, "http");
    strcpy((char*)vm_base + 0x110, "127.0.0.1");
    strcpy((char*)vm_base + 0x140, "/list.jsp");
    strcpy((char*)vm_base + 0x180, "GET");

    lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    if (lfd < 0 || bind(lfd, (struct sockaddr*)&a, sizeof a) != 0 || listen(lfd, 4) != 0 ||
        getsockname(lfd, (struct sockaddr*)&a, &al) != 0) {
        puts("SKIP: no loopback listener");
        return 0;
    }
    port = ntohs(a.sin_port);
    if (cellHttpInit(NULL, 0) != CELL_OK ||
        cellHttpCreateClient((CellHttpClientId*)(uintptr_t)CLIENT) != CELL_OK) { puts("FAIL: init"); return 1; }
    client = *(CellHttpClientId*)(vm_base + CLIENT);   /* written host-endian */

    CHECK(cellHttpInitCookie != NULL, "cellHttpInitCookie exists");
    CHECK(cellHttpRequestSetHeader != NULL, "cellHttpRequestSetHeader exists");
    CHECK(cellHttpRequestGetAllHeaders != NULL, "cellHttpRequestGetAllHeaders exists");
    if (cellHttpInitCookie)
        CHECK(cellHttpInitCookie((void*)(uintptr_t)POOL, 0x2800) == CELL_OK, "InitCookie accepted");

    static char req[16384];

    /* 1: set, replace, refuse, sanitise, list, and the request as the server got it. */
    if (cellHttpRequestSetHeader && cellHttpRequestGetAllHeaders) {
        CellHttpTransId t = new_trans();
        CHECK(set_header(t, "X-Test", "one") == CELL_OK, "SetHeader adds X-Test");
        CHECK(set_header(t, "x-test", "two") == CELL_OK, "SetHeader replaces x-test (case-insensitive)");
        CHECK(set_header(t, "X-Bad:Name", "v") != CELL_OK, "a name containing ':' is refused");
        CHECK(set_header(t, "X-Inject", "a\r\nX-Evil: 1") == CELL_OK, "SetHeader accepts a value with CR/LF");
        CHECK(set_header(t, "Host", "other.example") == CELL_OK, "SetHeader accepts Host");
        CHECK(set_header(t, "Content-Length", "7") == CELL_OK, "SetHeader accepts Content-Length");

        s32 r = cellHttpRequestGetAllHeaders(t, NULL, (u32*)(uintptr_t)ITEMS, NULL, 0, (u32*)(uintptr_t)REQUIRED);
        u32 need = vm_read32(REQUIRED);
        CHECK(r == CELL_OK && need > 0 && vm_read32(ITEMS) == 0, "size query: %u bytes required", need);
        r = cellHttpRequestGetAllHeaders(t, (void*)(uintptr_t)HEADERS, (u32*)(uintptr_t)ITEMS,
                                         (void*)(uintptr_t)POOL, need, (u32*)(uintptr_t)REQUIRED);
        u32 items = vm_read32(ITEMS), arr = vm_read32(HEADERS);
        CHECK(r == CELL_OK && items == 4 && arr == POOL, "%u headers at 0x%X", items, arr);
        if (items >= 1) {
            const char* nm = (const char*)vm_base + vm_read32(arr);
            const char* vl = (const char*)vm_base + vm_read32(arr + 4);
            CHECK(strcasecmp(nm, "X-Test") == 0 && strcmp(vl, "two") == 0, "first header \"%s: %s\"", nm, vl);
        }

        send_and_read(t, 0, 0, req, sizeof req);
        CHECK(count_lines(req, "X-Test: two\r\n") == 1 && count_lines(req, "X-Test:") == 1,
              "one X-Test line with the replaced value");
        CHECK(count_lines(req, "X-Evil:") == 0, "CR/LF in a value did not start a header line");
        CHECK(count_lines(req, "Host:") == 1, "one Host line (%d)", count_lines(req, "Host:"));
        CHECK(count_lines(req, "Content-Length:") <= 1, "at most one Content-Length line (%d)",
              count_lines(req, "Content-Length:"));
        cellHttpDestroyTransaction(t);
    }

    /* 2: more request headers than the request buffer holds. 12 headers of ~500 bytes are ~6 KB against a 4 KB
     * buffer. Uses AddRequestHeader, which master has, so this part runs on the old code too. */
    {
        CellHttpTransId t = new_trans();
        char val[512];
        memset(val, 'v', 500); val[500] = 0;
        for (int i = 0; i < 12; i++) {
            char nm[16];
            snprintf(nm, sizeof nm, "X-Pad-%02d", i);
            cellHttpAddRequestHeader(t, (const char*)(uintptr_t)gstr(nm), (const char*)(uintptr_t)gstr(val));
        }
        size_t n = send_and_read(t, 0, 0, req, sizeof req);
        CHECK(n > 0 && n <= 4096, "request is %zu bytes (the buffer holds 4096)", n);
        CHECK(n >= 4 && memcmp(req + n - 4, "\r\n\r\n", 4) == 0, "request ends with the blank line");
        CHECK(strncmp(req, "GET /list.jsp HTTP/1.1\r\n", 24) == 0, "request line intact");
        cellHttpDestroyTransaction(t);
    }

    /* 3: a request body. */
    {
        CellHttpTransId t = new_trans();
        send_and_read(t, gstr("name=value"), 10, req, sizeof req);
        const char* end = strstr(req, "\r\n\r\n");
        CHECK(end && strcmp(end + 4, "name=value") == 0, "the body on the wire is \"%s\"", end ? end + 4 : "(no request)");
        cellHttpDestroyTransaction(t);
    }

    cellHttpDestroyClient(client);
    cellHttpEnd();
    close(lfd);
    free(vm_base);
    printf("%s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
#endif
