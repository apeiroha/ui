/* Regression for ui_ChanRecvOk: distinguish "value received" from
 * "channel closed and empty" (Go's v, ok := <-ch). */
#include "ui.h"

#include <stdio.h>

static int failed;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); failed++; } \
} while (0)

int main(void)
{
    if (ui_Init() != 0) { printf("ui_Init failed\n"); return 2; }

    uint64_t ch = ui_NewChan(sizeof(int), 1);
    CHECK(ch != 0, "NewChan");

    int v = 41;
    ui_ChanSend(ch, &v);
    int got = 0;
    int ok = ui_ChanRecvOk(ch, &got);
    CHECK(ok == 1 && got == 41, "buffered value -> ok=1");

    ui_ChanClose(ch);
    got = 7;
    ok = ui_ChanRecvOk(ch, &got);
    CHECK(ok == 0 && got == 0, "closed empty -> ok=0, zero value");

    /* Closed with buffered data: drain values with ok=1, then ok=0. */
    uint64_t ch2 = ui_NewChan(sizeof(int), 2);
    int a = 1, b = 2;
    ui_ChanSend(ch2, &a);
    ui_ChanSend(ch2, &b);
    ui_ChanClose(ch2);
    int x = 0;
    CHECK(ui_ChanRecvOk(ch2, &x) == 1 && x == 1, "closed buffered #1");
    CHECK(ui_ChanRecvOk(ch2, &x) == 1 && x == 2, "closed buffered #2");
    CHECK(ui_ChanRecvOk(ch2, &x) == 0 && x == 0, "closed drained");

    /* Non-blocking variant. */
    uint64_t ch3 = ui_NewChan(sizeof(int), 1);
    int tv = 0, tok = -1;
    CHECK(ui_ChanTryRecvOk(ch3, &tv, &tok) == false, "try empty would block");
    int t1 = 9;
    ui_ChanSend(ch3, &t1);
    tok = -1;
    CHECK(ui_ChanTryRecvOk(ch3, &tv, &tok) == true && tok == 1 && tv == 9,
          "try value ok=1");
    ui_ChanClose(ch3);
    tok = -1;
    CHECK(ui_ChanTryRecvOk(ch3, &tv, &tok) == true && tok == 0 && tv == 0,
          "try closed ok=0");

    ui_ChanFree(ch);
    ui_ChanFree(ch2);
    ui_ChanFree(ch3);
    ui_Fini();

    if (failed) { printf("chan recv ok: %d FAIL\n", failed); return 1; }
    printf("chan recv ok: PASS\n");
    return 0;
}
