// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runs on the tablet, it needs 4 KiB pages. New memory filled ahead of its use (patch 0098, vm.zero_fill_around) must look
// exactly as before: zero until written, inside its own mapping only, private to its process, and nothing but its own file's bytes in
// a file's private mapping. Run it with vm.zero_fill_around at 0, 16384 and 65536; each run takes about two seconds.
//   xcrun clang -O1 -Wall -arch arm64 -mmacosx-version-min=14.0 tools/tablet/opd-zero-fill-check.c -o zfa && codesign -s - -f zfa
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#define P 4096ul
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static sigjmp_buf out;
static void caught(int s) { siglongjmp(out, s); }
static int faults(volatile uint8_t *p, int write) { int s = sigsetjmp(out, 1); if (s) return 1; if (write) *p = 1; else (void)*p; return 0; }
static uint64_t mark(size_t page, uint64_t salt) { return (page + 1) * 0x9e3779b97f4a7c15ull ^ salt; }
static void put(uint8_t *a, size_t page, uint64_t salt) { uint64_t *w = (uint64_t *)(a + page * P); w[0] = mark(page, salt); w[P / 8 - 1] = ~mark(page, salt); }
static int is(uint8_t *a, size_t page, uint64_t salt) { uint64_t *w = (uint64_t *)(a + page * P); return w[0] == mark(page, salt) && w[P / 8 - 1] == ~mark(page, salt); }
static int zero(uint8_t *a, size_t page) { uint64_t *w = (uint64_t *)(a + page * P); for (size_t i = 0; i < P / 8; i++) if (w[i]) return 0; return 1; }
static uint8_t *area(size_t pages) { mach_vm_address_t a = 0; CHECK(!mach_vm_map(mach_task_self(), &a, pages * P, 0xffff, VM_FLAGS_ANYWHERE, 0, 0, 0, VM_PROT_DEFAULT, VM_PROT_ALL, VM_INHERIT_COPY)); return (uint8_t *)a; }
static void drop(uint8_t *a, size_t pages) { CHECK(!mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)a, pages * P)); }

static void contents(void) {            // random pages of random mappings, written in random or rising order
    for (int round = 0; round < 1500; round++) {
        size_t pages = 1 + arc4random_uniform(80), skip = arc4random_uniform(16); uint8_t *all = area(pages + skip + 16), *a = all + skip * P, used[80] = {0};
        if (skip) CHECK(!mprotect(all, skip * P, PROT_NONE));
        CHECK(!mprotect(a + pages * P, (16) * P, PROT_NONE));
        size_t writes = 1 + arc4random_uniform((uint32_t)pages); int rising = arc4random_uniform(2);
        for (size_t i = 0; i < writes; i++) { size_t p = rising ? i : arc4random_uniform((uint32_t)pages); put(a, p, round); used[p] = 1; }
        for (size_t p = 0; p < pages; p++) CHECK(used[p] ? is(a, p, round) : zero(a, p));
        if (skip) CHECK(faults(a - 1, 0)); CHECK(faults(a + pages * P, 0));
        drop(all, pages + skip + 16);
    }
}
static void edges(void) {               // a hole, a read-only page and freed pages inside one 16 KiB block
    for (int round = 0; round < 400; round++) {
        uint8_t *a = area(16);
        drop(a + 1 * P, 1); CHECK(!mprotect(a + 2 * P, P, PROT_READ));
        put(a, 0, round); put(a, 3, round);
        CHECK(faults(a + 1 * P, 0)); CHECK(zero(a, 2)); CHECK(faults(a + 2 * P, 1)); CHECK(is(a, 0, round) && is(a, 3, round));
        put(a, 8, round); CHECK(!madvise(a + 8 * P, 4 * P, MADV_ZERO)); CHECK(zero(a, 8)); put(a, 9, round); CHECK(is(a, 9, round) && zero(a, 10));
        uint8_t *again = mmap(a + 12 * P, 4 * P, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0); CHECK(again == a + 12 * P);
        put(a, 13, round); CHECK(zero(a, 12) && zero(a, 14) && zero(a, 15) && is(a, 13, round));
        drop(a, 1); drop(a + 2 * P, 14);
    }
}
static void forks(void) {               // copy on write in both directions, and memory that is really shared
    for (int round = 0; round < 60; round++) {
        uint8_t *a = area(32), *s = mmap(0, 32 * P, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0); CHECK(s != MAP_FAILED);
        put(a, 0, 1); put(a, 9, 1); put(s, 1, 1);
        pid_t c = fork(); CHECK(c >= 0);
        if (!c) { CHECK(is(a, 0, 1) && zero(a, 1) && is(s, 1, 1)); put(a, 1, 2); put(a, 0, 2); put(a, 10, 2); put(s, 2, 2); CHECK(is(a, 0, 2) && is(a, 9, 1) && zero(a, 2) && zero(a, 11)); _exit(0); }
        put(a, 2, 3); put(a, 8, 3); int st; CHECK(waitpid(c, &st, 0) == c && !st);
        CHECK(is(a, 0, 1) && zero(a, 1) && is(a, 2, 3) && is(a, 8, 3) && is(a, 9, 1) && zero(a, 10) && zero(a, 3)); CHECK(is(s, 1, 1) && is(s, 2, 2) && zero(s, 0) && zero(s, 3));
        drop(a, 32); CHECK(!munmap(s, 32 * P));
    }
}
static void files(void) {               // a private mapping of a file keeps the file's bytes beside the page that was written
    char name[] = "/private/tmp/zfa.XXXXXX"; int f = mkstemp(name); CHECK(f >= 0); unlink(name);
    uint8_t *b = malloc(32 * P); for (size_t p = 0; p < 32; p++) { memset(b + p * P, (int)p + 1, P); put(b, p, 7); } CHECK(write(f, b, 30 * P + 100) == 30 * P + 100);
    for (int round = 0; round < 200; round++) {
        uint8_t *a = mmap(0, 32 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE, f, 0); CHECK(a != MAP_FAILED);
        size_t w = arc4random_uniform(30); put(a, w, 8);
        for (size_t p = 0; p < 30; p++) CHECK(p == w ? is(a, p, 8) : !memcmp(a + p * P, b + p * P, P));
        CHECK(!memcmp(a + 30 * P, b + 30 * P, 100)); for (size_t i = 100; i < P; i++) CHECK(!a[30 * P + i]);
        CHECK(!munmap(a, 32 * P));
    }
    close(f); free(b);
}
static uint8_t *race; static _Atomic int go, left; static int threads = 8;
static void *racer(void *x) { size_t me = (size_t)x; for (int r = 1; r <= 400; r++) { while (atomic_load(&go) != r) {} for (size_t p = me; p < 256; p += (size_t)threads) put(race, p, (uint64_t)r); atomic_fetch_sub(&left, 1); } return 0; }
static void races(void) {               // eight threads on neighbouring pages of the same blocks
    pthread_t t[8]; for (size_t i = 0; i < 8; i++) CHECK(!pthread_create(&t[i], 0, racer, (void *)i));
    for (int r = 1; r <= 400; r++) { race = area(256); atomic_store(&left, threads); atomic_store(&go, r); while (atomic_load(&left)) {} for (size_t p = 0; p < 256; p++) CHECK(is(race, p, (uint64_t)r)); drop(race, 256); }
    for (int i = 0; i < 8; i++) pthread_join(t[i], 0);
}
int main(void) {
    struct sigaction s = {.sa_handler = caught}; sigaction(SIGBUS, &s, 0); sigaction(SIGSEGV, &s, 0);
    contents(); edges(); forks(); files(); races(); puts("PASS zfa: contents, edges, copy on write, shared, private files, races"); return 0;
}
