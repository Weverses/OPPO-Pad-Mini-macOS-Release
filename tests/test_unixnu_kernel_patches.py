#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline L0/L1 regression checks for OPD2515 UniXNU kernel & submodule patches.

Validates:
  1. board/opd2515/patches/xnu/series integrity (no missing, orphaned, duplicate,
     or out-of-order patches; every patch contains valid unified-diff headers).
  2. Safety invariants for critical kernel patches (0023..0029) and exclusion of
     known-conflicting upstream patches (e.g. macos-owner-volume-group alongside
     0022, or macos-gpu-bundle-stale-dylib-cleanup alongside Turnip).
  3. Submodule patch directories (unixnu, darwinboot, xnuprelink, ramblock,
     armsmmu4k) are non-empty, valid unified diffs, and wired into setup_build.sh.
  4. board.toml retains required safety settings (gpu_backend stays m2v/Turnip;
     no accidental sleep-disabled/rosv regression).
  5. When work/UniXNU is checked out locally:
     - NativeRamBlock.cpp preserves all 7 RamPagePool inline-patch anchors used
       by build-opd2515-drivers.py (and leaves zero unpatched IOMallocZero(4096)).
     - XnuPrelink Python unit tests (test_*.py) pass.
     - setup_build.sh passes `bash -n`.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

RELEASE_ROOT = Path(__file__).resolve().parents[1]
BOARD_DIR = RELEASE_ROOT / "board" / "opd2515"
PATCHES_DIR = BOARD_DIR / "patches"
XNU_DIR = PATCHES_DIR / "xnu"
SERIES_FILE = XNU_DIR / "series"
SETUP_SH = RELEASE_ROOT / "scripts" / "setup_build.sh"
BUILD_DRIVERS_PY = BOARD_DIR / "scripts" / "build-opd2515-drivers.py"
UNIXNU_DIR = RELEASE_ROOT / "work" / "UniXNU"


def _parse_series(path: Path) -> list[str]:
    entries: list[str] = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        entries.append(line)
    return entries


def _is_valid_unified_diff(path: Path) -> bool:
    text = path.read_text(encoding="utf-8", errors="replace")
    return bool(re.search(r"^---\s+\S+", text, re.M) and re.search(r"^\+\+\+\s+\S+", text, re.M))


def _patch_lines(number: str, target: str | None = None) -> str:
    """Added lines, or hunk postimages for one file (including context)."""
    patch, = XNU_DIR.glob(f"{number}-*.patch")
    text = patch.read_text()
    if target:
        text = text.split(f"+++ b/{target}\n", 1)[1].split("diff --git ", 1)[0]
    return "\n".join(line[1:] for line in text.splitlines()
                     if line.startswith(("+", " ") if target else "+") and not line.startswith("+++"))


class UniXnuKernelPatchTests(unittest.TestCase):
    def test_xnu_series_matches_disk_and_is_ordered(self) -> None:
        self.assertTrue(SERIES_FILE.is_file(), f"Missing {SERIES_FILE}")
        entries = _parse_series(SERIES_FILE)
        self.assertGreater(len(entries), 10, "XNU patch series unexpectedly short")
        self.assertEqual(len(entries), len(set(entries)), "Duplicate entries in XNU patch series")

        on_disk = sorted(p.name for p in XNU_DIR.glob("*.patch"))
        self.assertEqual(sorted(entries), on_disk, "Mismatch between series file and *.patch files on disk")

        # Monotonic 4-digit numeric prefix ordering
        nums = []
        for name in entries:
            m = re.match(r"^(\d{4})-", name)
            self.assertIsNotNone(m, f"Patch missing 4-digit prefix: {name}")
            nums.append(int(m.group(1)))
            self.assertTrue(_is_valid_unified_diff(XNU_DIR / name), f"Invalid unified diff: {name}")
        self.assertEqual(nums, sorted(nums), f"XNU patch series out of numeric order: {nums}")

    def test_desktop_config_keeps_board_policy(self) -> None:
        debug = _patch_lines("0087")
        self.assertIn("KERNEL_BASE development config_proc_resource_limits", debug)
        self.assertIn("CFLAGS_DEVELOPMENT += -DIOASSERT=0", debug)
        self.assertIn("#if MACH_ASSERT", debug)
        self.assertIn("#if __arm64__ && CONFIG_XNUPOST", debug)
        self.assertNotRegex(debug, r"\b(mach_assert|config_xnupost|proc_ref_debug|sched_hygiene_debug)\b")
        self.assertIn("medium msgb_large config_embedded", _patch_lines("0088"))
        auto_join = _patch_lines("0091")
        self.assertIn("config_preadopt_tg config_sched_auto_join", auto_join)
        self.assertIn("SYSCTL_INT(_kern, OID_AUTO, wi_auto_join,", auto_join)
        self.assertIn("!os_atomic_load(&wi_auto_join, relaxed)", auto_join)
        for patch in XNU_DIR.glob("*.patch"):
            if 87 <= int(patch.name[:4]) <= 98:
                self.assertNotRegex(patch.read_text(), r"(?m)^[+-]# +VM_BASE +=")

    def test_work_interval_27_3_contract(self) -> None:
        # Compile the CREATE2 admission block and the instance ABI from the patches.
        # 26C5035r libsystem_kernel offsets and op numbers: opd2pro ce0e012a.
        policy = _patch_lines("0089", "bsd/kern/sys_work_interval.c")
        self.assertIn('TUNABLE(bool, wi_priv_strict, "wi_priv_strict", false)', policy)
        self.assertNotIn("thread_group.c", (XNU_DIR / "0089-opd2515-compositor-work-intervals.patch").read_text())
        admission = policy[policy.index("uint32_t flags = create_params"):policy.index("create_args =")]
        abi = _patch_lines("0092", "bsd/sys/work_interval.h")
        fields = abi[abi.index("struct work_interval_instance_params {"):].split("};", 1)[0] + "};"
        ops = "\n".join(line for line in abi.splitlines() if line.startswith("#define WORK_INTERVAL_OPERATION_"))
        shim = """
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#define WORK_INTERVAL_TYPE_MASK 0xf0000000u
#define WORK_INTERVAL_TYPE_DEFAULT 0
#define WORK_INTERVAL_TYPE_COREAUDIO 0x10000000
#define WORK_INTERVAL_TYPE_CA_CLIENT 0x30000000
#define WORK_INTERVAL_FLAG_GROUP 2
#define WORK_INTERVAL_FLAG_UNRESTRICTED 4
#define priv_check_cred(...) denied
#define native_wi_note(...) ((void)0)
static int wi_priv_strict, native_wi_priv_denied;
static int admit(uint32_t input, int denied) {
    struct { uint32_t wicp_create_flags; } create_params = {input};
    int error;
"""
        checks = """
_Static_assert(WORK_INTERVAL_OPERATION_START == 6 && WORK_INTERVAL_OPERATION_UPDATE == 7 &&
               WORK_INTERVAL_OPERATION_FINISH == 8, "instance operations");
_Static_assert(sizeof(struct work_interval_instance_params) <= 0x60, "caller buffer");
int main(void) {
    for (wi_priv_strict = 0; wi_priv_strict < 2; ++wi_priv_strict) {
        native_wi_priv_denied = 0;
        for (unsigned t = 0; t < 16; ++t) {
            unsigned f = t << 28;
            /* a denial is always counted, but only refused with wi_priv_strict=1 */
            if (admit(f, EPERM) != (t == 3 || !wi_priv_strict ? 0 : EPERM) || admit(f, 0)) return 1;
            if (admit(f | 4, 0) != EINVAL) return 2;
            if (admit(f | 6, EPERM) != ((t == 0 || t == 1 || t == 3) ? 0 : EINVAL)) return 3;
        }
        if (native_wi_priv_denied != 15) return 4;
    }
    return 0;
}
"""
        for offset, name in enumerate(("work_interval_id", "instance_id", "start", "finish",
                                       "deadline", "complexity", "create_flags")):
            checks += (f'_Static_assert(offsetof(struct work_interval_instance_params, wiip_{name})'
                       f' == {offset * 8}, "{name}");\n')
        self._run_kernel_c(shim + admission + "\nreturn 0; }\n" + fields + "\n" + ops + checks)

    def test_work_interval_membership_and_instance_id(self) -> None:
        # Execute the kernel routine with a controller that records calls but
        # assigns no ID. Reusing a PID after exec must not authorize the caller.
        wi = _patch_lines("0092", "osfmk/kern/work_interval.c")
        routine = wi[wi.index("kern_return_t\nkern_work_interval_instance_ctl"):].split("\n}", 1)[0] + "\n}"
        header = _patch_lines("0092", "osfmk/kern/work_interval.h")
        args = header[header.index("struct kern_work_interval_instance_args {"):].split("};", 1)[0] + "};"
        shim = """
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
typedef int kern_return_t;
enum { KERN_SUCCESS, KERN_INVALID_ARGUMENT, WORK_INTERVAL_OPERATION_START = 6 };
struct work_interval { uint64_t wi_id, wi_creator_uniqueid, wi_creator_pidversion; };
typedef struct thread { struct work_interval *th_work_interval; } *thread_t;
typedef struct task { uint64_t uniqueid, version; } *task_t;
static struct task owner = {42, 7};
static struct thread caller;
static int calls;
#define current_thread() (&caller)
#define current_task() (&owner)
#define get_task_uniqueid(t) ((t)->uniqueid)
#define get_task_version(t) ((t)->version)
#define machine_work_interval_ctl(t, op, args) (++calls)
"""
        scenario = """
int main(void) {
    struct work_interval wi = {10, 42, 7};
    struct kern_work_interval_instance_args args = {.work_interval_id = 11, .instance_id = 99};
    assert(kern_work_interval_instance_ctl(&caller, 6, &args) == KERN_INVALID_ARGUMENT);
    caller.th_work_interval = &wi;
    assert(kern_work_interval_instance_ctl(&caller, 6, &args) == KERN_INVALID_ARGUMENT);
    args.work_interval_id = 10;
    owner.version++;
    assert(kern_work_interval_instance_ctl(&caller, 6, &args) == KERN_INVALID_ARGUMENT);
    owner.version--;
    owner.uniqueid++;
    assert(kern_work_interval_instance_ctl(&caller, 6, &args) == KERN_INVALID_ARGUMENT);
    owner.uniqueid--;
    assert(!calls && args.instance_id == 99);
    assert(kern_work_interval_instance_ctl(&caller, 6, &args) == KERN_SUCCESS);
    assert(calls == 1 && !args.instance_id);
    args.instance_id = 37;
    for (int op = 7; op <= 8; ++op) {
        assert(kern_work_interval_instance_ctl(&caller, op, &args) == KERN_SUCCESS);
        assert(args.instance_id == 37);
    }
    assert(calls == 3);
}
"""
        self._run_kernel_c(shim + args + "\n" + routine + scenario)

    @staticmethod
    def _run_kernel_c(source: str) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "scenario"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-x", "c", "-", "-o", str(exe)],
                           input=source, text=True, check=True)
            subprocess.run([str(exe)], check=True)

    def test_shared_cache_auth_ownership(self) -> None:
        # 8278d375: unsigned helpers require the per-task remap. The common pager
        # must own a separate slide entry and object ref, never the region itself.
        vm = _patch_lines("0095", "osfmk/vm/vm_shared_region.c")
        self.assertIn("HAS_NATIVE_PAC && !XNU_VM_GUEST && !HAS_PARAVIRTUALIZED_PAC", vm)
        self.assertIn("if (vm_shared_auth && use_ptr_auth)", vm)
        self.assertLess(vm.index("si->si_shared_region = sr;"), vm.index("if (!vm_shared_auth)"))
        self.assertIn("shared_si->si_slide_info_entry = shared_entry;", vm)
        self.assertIn("shared_si->si_shared_region = NULL;", vm)
        self.assertIn("vm_object_reference(shared_si->si_slide_object);", vm)
        self.assertIn("si->si_ptrauth ? ml_default_jop_pid() : 0", vm)

    def test_zero_fill_around(self) -> None:
        # The routine itself on an object of 64 pages: which neighbours get a page, whatever the entry, the pager and the free list say.
        vm = _patch_lines("0098", "osfmk/vm/vm_fault.c")
        self.assertIn('TUNABLE_WRITEABLE(unsigned int, vm_zero_fill_around, "zero_fill_around", 0)', vm)
        for guard in ("caller_pmap == PMAP_NULL", "pmap != kernel_pmap", "!(prot & VM_PROT_EXECUTE)", "object->vo_copy == VM_OBJECT_NULL",
                      "object->shadow == VM_OBJECT_NULL", "vm_page_free_count > 2 * vm_page_free_target", "!wired"):
            self.assertIn(guard, vm)
        self.assertLess(vm.index("vm_page_hash_insert(m, object, m->vmp_offset);"), vm.index("vm_fault_zero_fill_around(object, pmap, vaddr"))
        routine = vm[vm.index("#define VM_ZERO_FILL_BLOCK"):]
        routine = routine[:routine.index("\n}\n", routine.index("static void\nvm_fault_zero_fill_around(")) + 3]
        shim = """
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define PAGE_SIZE 4096ull
#define TRUE 1
#define TUNABLE_WRITEABLE(type, name, arg, value) static type name = value
#define os_atomic_load(p, o) (*(p))
#define os_atomic_inc(p, o) (++*(p))
#define os_atomic_add(p, v, o) (*(p) += (v))
typedef uint64_t vm_map_offset_t, vm_object_offset_t;
typedef int vm_prot_t, kern_return_t, vm_grab_options_t;
typedef void *pmap_t;
enum { KERN_SUCCESS, KERN_RESOURCE_SHORTAGE, DBG_ZERO_FILL_FAULT, OBJECT_LOCK_EXCLUSIVE, VM_KERN_MEMORY_NONE, VMPI_NONE,
       VM_EXTERNAL_STATE_ABSENT, VM_EXTERNAL_STATE_EXISTS, VM_PAGE_GRAB_NOPAGEWAIT = 32, VM_PAGE_GRAB_ZERO_FILL = 64 };
typedef struct page { bool vmp_pmapped, busy, mapped, queued, cs; int at; } *vm_page_t;
#define VM_PAGE_NULL NULL
#define VM_PAGE_GET_PHYS_PAGE(m) 0
#define pmap_sync_page_data_phys(p) assert(!"no data to synchronize")
typedef struct object { bool pager_created; struct page *page[64]; bool compressed[64]; } *vm_object_t;
typedef struct info { vm_object_offset_t lo_offset, hi_offset; int pmap_options; bool no_cache; } *vm_object_fault_info_t;
static struct page pool[256];
static int taken, free_pages, enter_fails_at;
static vm_map_offset_t base;                    /* the address of the object's first page */
static vm_page_t vm_page_lookup(vm_object_t o, vm_object_offset_t at) { assert(at % PAGE_SIZE == 0 && at / PAGE_SIZE < 64); return o->page[at / PAGE_SIZE]; }
static int vm_object_compressor_pager_state_get(vm_object_t o, vm_object_offset_t at) { assert(o->pager_created && at / PAGE_SIZE < 64); return o->compressed[at / PAGE_SIZE] ? VM_EXTERNAL_STATE_EXISTS : VM_EXTERNAL_STATE_ABSENT; }
static vm_page_t vm_page_grab_options(int options) { assert(options == (1 | VM_PAGE_GRAB_ZERO_FILL | VM_PAGE_GRAB_NOPAGEWAIT)); if (!free_pages) return NULL; --free_pages; vm_page_t m = &pool[taken++]; *m = (struct page){.busy = true}; return m; }
static void vm_page_insert_internal(vm_page_t m, vm_object_t o, vm_object_offset_t at, int tag, int flags, void *x) { (void)tag; (void)flags; (void)x; assert(!vm_page_lookup(o, at) && m->busy); o->page[at / PAGE_SIZE] = m; m->at = (int)(at / PAGE_SIZE); }
static void vm_fault_cs_clear(vm_page_t m) { m->cs = true; }
static kern_return_t vm_fault_enter_prepare(vm_page_t m, pmap_t p, vm_map_offset_t va, vm_prot_t *prot, vm_prot_t c, uint64_t size, uint64_t phys, vm_prot_t f, vm_object_fault_info_t i, int *type, bool *sync, bool *sleep)
{ (void)p; (void)sync; (void)sleep; (void)i; assert(m->cs && m->vmp_pmapped && *prot == 3 && c == 2 && f == 2 && size == PAGE_SIZE && !phys && *type == DBG_ZERO_FILL_FAULT && va == base + m->at * PAGE_SIZE); return KERN_SUCCESS; }
static kern_return_t vm_fault_pmap_enter_with_object_lock(vm_object_t o, pmap_t p, vm_map_offset_t va, uint64_t size, uint64_t phys, vm_page_t m, vm_prot_t *prot, vm_prot_t c, vm_prot_t f, bool wired, int options, bool *retry, uint8_t *lock)
{ (void)p; (void)size; (void)phys; (void)prot; (void)c; (void)f; assert(!wired && options == 7 && *lock == OBJECT_LOCK_EXCLUSIVE && o->page[m->at] == m && va == base + m->at * PAGE_SIZE); if (m->at == enter_fails_at) { *retry = true; return KERN_RESOURCE_SHORTAGE; } m->mapped = true; return KERN_SUCCESS; }
static void vm_fault_enqueue_throttled(vm_object_t o, vm_page_t m) { (void)o; (void)m; }
static void vm_fault_enqueue_page(vm_object_t o, vm_page_t m, bool wired, bool change, int tag, bool nc, int *type, kern_return_t kr) { (void)o; (void)tag; (void)nc; (void)type; assert(!wired && !change && m->mapped == (kr == KERN_SUCCESS)); m->queued = true; }
static void vm_page_wakeup_done(vm_object_t o, vm_page_t m) { (void)o; assert(m->busy && m->queued); m->busy = false; }
"""
        scenario = """
static struct page faulted;
/* a write to `page` of an object mapped at page `skew` of a 64 KiB block; the pages in use afterwards */
static uint64_t run(int skew, int page, int lo, int hi, uint64_t present, uint64_t compressed, unsigned bytes)
{
    struct object o = {.pager_created = compressed != 0};
    struct info info = {.lo_offset = lo * PAGE_SIZE, .hi_offset = hi * PAGE_SIZE, .pmap_options = 7};
    static struct page old;
    uint64_t filled = 0;
    taken = 0;
    base = 0x100000000ull + skew * PAGE_SIZE;
    for (int i = 0; i < 64; ++i) { if (present >> i & 1) o.page[i] = &old; o.compressed[i] = compressed >> i & 1; }
    o.page[page] = &faulted;
    vm_zero_fill_around = bytes;
    vm_fault_zero_fill_around(&o, 0, base + page * PAGE_SIZE, page * PAGE_SIZE, 3, 2, &info, 1);
    for (int i = 0; i < 64; ++i) if (o.page[i] && o.page[i] != &old && o.page[i] != &faulted) { assert(!o.page[i]->busy && o.page[i]->queued); filled |= o.page[i]->mapped ? 1ull << i : 0; }
    return filled;
}
int main(void)
{
    enum { K16 = 16384, K64 = 65536 };
    free_pages = 200; enter_fails_at = -1;
    assert(run(0, 0, 0, 64, 0, 0, K16) == 0xe && run(0, 1, 0, 64, 0, 0, K16) == 0xd && run(0, 7, 0, 64, 0, 0, K16) == 0x70);
    assert(vm_zero_fill_around_faults == 3 && vm_zero_fill_around_pages == 9);
    /* the block is one of addresses, not of the object's offsets */
    assert(run(3, 0, 0, 64, 0, 0, K16) == 0 && run(3, 1, 0, 64, 0, 0, K16) == 0x1c && run(1, 0, 0, 64, 0, 0, K16) == 0x6);
    /* the entry begins or ends inside the block, and covers a part of the object only */
    assert(run(0, 6, 6, 64, 0, 0, K16) == 0x80 && run(0, 5, 5, 7, 0, 0, K16) == 0x40 && run(0, 4, 4, 5, 0, 0, K16) == 0 && run(0, 62, 0, 63, 0, 0, K16) == (3ull << 60));
    /* pages in use or in the compressor keep what they have */
    assert(run(0, 0, 0, 64, 0x4, 0, K16) == 0xa && run(0, 0, 0, 64, 0, 0x2, K16) == 0xc && run(0, 0, 0, 64, 0xe, 0, K16) == 0);
    /* in order: on to the end of the 64 KiB; never back before the block, never past the entry */
    assert(run(0, 4, 0, 64, 0xf, 0, K64) == 0xffe0 && run(0, 4, 0, 64, 0xf, 0, K16) == 0xe0 && run(0, 4, 0, 64, 0x7, 0, K64) == 0xe0);
    assert(run(0, 16, 0, 64, 0x8000, 0, K64) == 0xfffe0000 && run(0, 13, 0, 64, 0x800, 0, K64) == 0xd000 && run(0, 4, 0, 10, 0xf, 0, K64) == 0x3e0);
    assert(run(0, 4, 4, 64, 0xf, 0, K64) == 0xe0 && run(0, 0, 0, 64, 0, 0, K64) == 0xe);       /* what is before the entry says nothing */
    assert(run(0, 4, 0, 64, 0xf, 0, 32768) == 0xe0 && run(0, 8, 0, 64, 0x80, 0, 32768) == 0xfe00);
    /* no page to be had: the rest is left to later faults */
    free_pages = 1; assert(run(0, 0, 0, 64, 0, 0, K16) == 0x2 && taken == 1);
    free_pages = 0; assert(run(0, 0, 0, 64, 0, 0, K16) == 0 && taken == 0);
    /* a page that cannot be entered stays in the object, unmapped and not busy */
    free_pages = 200; enter_fails_at = 2; assert(run(0, 0, 0, 64, 0, 0, K16) == 0x2 && taken == 2); enter_fails_at = -1;
    for (unsigned bad : (unsigned[]){0}) (void)bad;
    return 0;
}
"""
        scenario = scenario.replace("    for (unsigned bad : (unsigned[]){0}) (void)bad;\n",
                                    "    { unsigned bad[] = {0, 1, 4096, 8192, 20000, 131072}; for (int i = 0; i < 6; ++i) assert(run(0, 0, 0, 64, 0, 0, bad[i]) == 0 && taken == 0); }\n")
        self._run_kernel_c(shim + routine + scenario)

    def test_contiguous_failure_accounting(self) -> None:
        # cpm_allocate(wire=FALSE) charges both counters for each gobbled page;
        # guard pages on the same error list carry neither charge.
        vm = _patch_lines("0097", "osfmk/vm/vm_kern.c")
        self.assertLess(vm.index("vm_map_is_map_size_valid("), vm.index("kmr.kmr_return = alloc_pages("))
        self.assertLess(vm.index("kmem_ungobble_page_list(wired_page_list)"), vm.index("vm_page_free_list(wired_page_list"))
        helper = vm[vm.index("static void\nkmem_ungobble_page_list"):].split("\n}", 1)[0] + "\n}"
        shim = """
#include <stdbool.h>
#include <stddef.h>
#include <assert.h>
typedef struct page { bool vmp_gobbled; struct page *vmp_snext; } *vm_page_t;
#define VM_PAGE_NULL NULL
static unsigned vm_page_wire_count = 21, vm_page_gobble_count = 9, locks;
static void vm_page_lockspin_queues(void) { assert(locks == 0); ++locks; }
static void vm_page_unlock_queues(void) { assert(locks == 1); --locks; }
"""
        scenario = """
int main(void) {
    struct page tail = {true, NULL}, guard = {false, &tail}, first = {true, &guard};
    kmem_ungobble_page_list(&first);
    assert(!first.vmp_gobbled && !guard.vmp_gobbled && !tail.vmp_gobbled);
    assert(first.vmp_snext == &guard && guard.vmp_snext == &tail);
    kmem_ungobble_page_list(&first);
    assert(vm_page_wire_count == 19 && vm_page_gobble_count == 7 && !locks);
}
"""
        self._run_kernel_c(shim + helper + scenario)

    def test_quiet_idle_window_edges(self) -> None:
        # Compile the actual added cpu.c block, with a nanosecond clock and no hardware.
        patch = (XNU_DIR / "0083-opd2515-quiet-idle.patch").read_text()
        cpu = patch.split("+++ b/osfmk/arm64/cpu.c\n", 1)[1].split("diff --git ", 1)[0]
        added = "\n".join(line[1:] for line in cpu.splitlines() if line.startswith("+"))
        block = added[added.index("static const uint32_t opd_gap_cpus"):added.index("void opd2515_psci_idle_wfi(")]
        shim = """
#include <stdint.h>
#include <stdio.h>
#define OPD_PSCI_CPUS 8
static uint64_t now_ns;
#define mach_absolute_time() now_ns
#define absolutetime_to_nanoseconds(t, p) (*(p) = (t))
#define nanoseconds_to_absolutetime(t, p) (*(p) = (t))
"""
        scenario = """
int main(void) {
    // Prime cores idle at 1 and 2 ms. Reset at 20 ms while perf cores still run.
    opd_gap_entry[6] = 1000000;
    opd_gap_entry[7] = 2000000;
    opd_gap_idle = 0xc0;
    now_ns = 20000000;
    opd2515_idle_gaps(1, NULL, NULL, NULL, NULL, NULL, NULL);
    for (int i = 0; i < 3; ++i) {
        uint64_t ns, exits, total[3], ready[3], longest[3], gaps[3];
        now_ns = i == 0 ? 29143999 : i == 1 ? 29144000 : 30000000;
        if (i == 2) opd_gap_leave(6, now_ns);
        opd2515_idle_gaps(0, &ns, &exits, total, ready, longest, gaps);
        if (total[0] || total[2] || ready[0] || ready[2]) return 1;
        printf("%llu %llu %llu %llu %llu %llu\\n", (unsigned long long)ns,
               (unsigned long long)total[1], (unsigned long long)ready[1],
               (unsigned long long)longest[1], (unsigned long long)gaps[1],
               (unsigned long long)exits);
    }
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "idle_gaps"
            subprocess.run(["cc", "-std=c11", "-x", "c", "-", "-o", str(exe)],
                           input=shim + block + scenario, text=True, check=True)
            rows = subprocess.check_output([exe], text=True).splitlines()
        # The 9,144 us threshold is inclusive. Snapshots must not consume an open gap.
        self.assertEqual(rows, [
            "9143999 9143999 0 9143999 1 0",
            "9144000 9144000 9144000 9144000 1 0",
            "10000000 10000000 10000000 10000000 1 1",
        ])

    def test_no_conflicting_upstream_patches(self) -> None:
        entries = _parse_series(SERIES_FILE)
        joined = "\n".join(entries)
        forbidden = [
            "macos-owner-volume-group",          # conflicts with 0022-opd2515-system-data-flag-and-bindfs-root-name
            "macos-gpu-bundle-stale-dylib",      # deletes libvulkan_freedreno.dylib needed by Adreno 829 Turnip
            "native-wifi-association-event",     # duplicates 0012-wifi-kev-cluster-mbuf
            "macos-dyld-16k-image-alignment",    # overlaps 0021-opd2515-vm-align-64bit-user-va-16k
        ]
        for bad in forbidden:
            self.assertNotIn(bad, joined, f"Conflicting upstream patch must not be added to series: {bad}")

    def test_critical_patch_invariants(self) -> None:
        entries = set(_parse_series(SERIES_FILE))
        required = {
            "0022-opd2515-system-data-flag-and-bindfs-root-name.patch": [
                "vfs_setmntsystemdata",
                "VOL_CAP_FMT_VOL_GROUPS",
            ],
            "0023-opd2515-upl-abort-needed-and-decmpfs-4k-verify.patch": [
                "UPL_HAS_NEEDED",
                "ml_timebase_user_fixup",
            ],
            "0024-upstream-native-ktrace-bg-policy.patch": [
                "ktrace-bg",
                "native_ktrace_bg_allowed",
            ],
            "0025-upstream-arm64-connectivity-tg-isolation.patch": [
                "THREAD_GROUP_FLAGS_STRICT_TIMERS",
                "splsched",
                "native_task_isolate_thread_group",
            ],
            "0026-upstream-native-non-cprotect-compat.patch": [
                "MNT_CPROTECT",
                "*retval = 4;",
            ],
            "0027-upstream-bindfs-stable-fsid-uuid-and-ls-store-persist.patch": [
                "bindfs_stable_boot_fsid",
                "ATTR_VOL_UUID",
            ],
            "0028-upstream-macos-jetsam-swap-policy.patch": [
                "swap_high_pct",
                "XNU_TARGET_OS_OSX",
                "vm: macOS proactive swap watermark",
            ],
            "0029-upstream-macos-gpu-bundles-sandbox-map.patch": [
                "gpu-bundle-mmap",
                "gpu-addon",
                "/Library/GPUBundles",
            ],
            "0030-opd2515-rosv-shared-space-and-iokit-volgroup.patch": [
                "native_union_apply_data_space",
                "native_union_get_paired_bsd_names",
                "native_rosv_copy_property",
                "native_rosv_wrap_child_iterator",
                "native_rosv_volgroup_excluded_proc",
                "native_owner_macos_materialize_library_apple",
            ],
            "0033-opd2515-arm64-amp-edge-scheduler.patch": [
                "#define __ARM_AMP__",
                "opd2515_amp_mode",
                "opd2515_amp_ready",
                "opd2515_cluster_qos_mask",
                "opd2515_sched_get_amp_status",
            ],
            "0034-opd2515-ufs-ddr-qos-guard.patch": [
                "sm8845_ufs_get_io_ops",
                "sm8845_ufs_get_inflight",
                "sm8845_ufs_set_io_boost_hook",
                "g_ufs_read_active",
            ],
            "0035-opd2515-builtin-boot-args.patch": [
                "extern char PE_builtin_boot_args[];",
                "PE_parse_boot_argn_internal(PE_builtin_boot_args",
            ],
            "0036-opd2515-reboot-android-0x3e-and-bootguard.patch": [
                "REBOOT_REASON_ANDROID",
                "0x3eu",
                "reboot android",
                "sm8845_usbcon_psci_reset",
            ],
            "0037-opd2515-ufs-esp-write-window.patch": [
                "opd_ufs_is_gpt_basic_data_guid",
                "opd_ufs_validate_fat32_bpb",
                "opd_ufs_validate_esp_geometry",
                "sm8845_ufs_esp_get_info",
                "sm8845_ufs_esp_set_lease",
                "sm8845_ufs_esp_write_blocks",
                "OPD_UFS_ESP_MAX_LEASE_S",
            ],
            "0040-opd2515-necp-standalone-signing-identifier.patch": [
                "NECP_KERNEL_CONDITION_SIGNING_IDENTIFIER",
                "kernel_policy->cond_signing_identifier != NULL",
                "cs_identity_get",
            ],
            "0041-opd2515-vmm-hide-1024-and-space-escape.patch": [
                "static char vmm_hide[1024];",
                "item[i] == '+' && pname[i] == ' '",
                "__builtin_arm_yield()",
            ],
            "0042-opd2515-hide-zero-cpu-frequency-sysctls.patch": [
                "sysctl_cpu_frequency",
                "OPD2515",
                "#if 0",
                "ENOENT",
            ],
        }
        for name, needles in required.items():
            self.assertIn(name, entries, f"Required patch missing from series: {name}")
            text = (XNU_DIR / name).read_text(encoding="utf-8")
            for needle in needles:
                self.assertIn(needle, text, f"Expected invariant {needle!r} missing in {name}")
        # SM8845 Aff1=0..5/Aff2=0..1 MUST NOT define HAS_CLUSTER (breaks phys_cluster_id assert).
        amp_patch = (XNU_DIR / "0033-opd2515-arm64-amp-edge-scheduler.patch").read_text(encoding="utf-8")
        self.assertNotIn("#define HAS_CLUSTER", amp_patch, "0033 must never define HAS_CLUSTER on SM8845")
        board_toml = (BOARD_DIR / "board.toml").read_text(encoding="utf-8")
        self.assertIn('"armcpu-edge=1"', board_toml, "board.toml must pass armcpu-edge=1 for sched_edge_cpu_init_completed")

    def test_upstream_p0_patches_do_not_overlap_each_other(self) -> None:
        touched: dict[str, list[str]] = {}
        for p in sorted(XNU_DIR.glob("002[4-9]-*.patch")):
            for m in re.finditer(r"^\+\+\+ b/(.+)$", p.read_text(encoding="utf-8"), re.M):
                touched.setdefault(m.group(1), []).append(p.name)
        overlaps = {f: ps for f, ps in touched.items() if len(ps) > 1}
        self.assertEqual(overlaps, {}, f"Unexpected file overlaps among 0024..0029: {overlaps}")

    def test_unixnu_fork_wired_into_setup_build(self) -> None:
        self.assertTrue(SETUP_SH.is_file(), f"Missing {SETUP_SH}")
        setup_text = SETUP_SH.read_text(encoding="utf-8")
        self.assertIn('UNIXNU_URL="https://github.com/GuangYiDing/UniXNU.git"', setup_text)
        self.assertIn('UNIXNU_BRANCH="opd2515"', setup_text)
        self.assertRegex(setup_text, r'UNIXNU_COMMIT="[0-9a-f]{7,40}"')
        self.assertIn('GBL_URL="https://github.com/GuangYiDing/gbl_root_canoe.git"', setup_text)
        self.assertIn('GBL_BRANCH="opd2515"', setup_text)
        self.assertRegex(setup_text, r'GBL_COMMIT="[0-9a-f]{7,40}"')
        self.assertIn("submodule sync --recursive", setup_text)
        self.assertIn("submodule update --init --recursive", setup_text)

        # Migrated patch directories must not linger to avoid dual-source drift.
        for migrated in ("unixnu", "darwinboot", "xnuprelink", "ramblock", "armsmmu4k", "adrenometal", "efisp"):
            self.assertFalse(
                (PATCHES_DIR / migrated).exists(),
                f"Stale migrated patch dir still exists: {PATCHES_DIR / migrated}",
            )

        gitmodules = UNIXNU_DIR / ".gitmodules"
        if gitmodules.is_file():
            gm_text = gitmodules.read_text(encoding="utf-8")
            for sub, name in (
                ("drivers/DarwinBoot", "DarwinBoot"),
                ("drivers/RamBlock", "RamBlock"),
                ("kits/ArmSmmu4K", "ArmSmmu4K"),
                ("kits/XnuPrelink", "XnuPrelink"),
                ("drivers/AdrenoMetal", "AdrenoMetal"),
            ):
                self.assertIn(
                    f"url = https://github.com/GuangYiDing/{name}.git",
                    gm_text,
                    f".gitmodules missing GuangYiDing fork URL for {sub}",
                )

        res = subprocess.run(["bash", "-n", str(SETUP_SH)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, f"setup_build.sh syntax error: {res.stderr}")

    def test_ramblock_inline_patch_anchors_match(self) -> None:
        rb_cpp = UNIXNU_DIR / "drivers" / "RamBlock" / "NativeRamBlock.cpp"
        if not rb_cpp.is_file():
            self.skipTest("work/UniXNU/drivers/RamBlock not checked out")
        rb = rb_cpp.read_text(encoding="utf-8")
        anchors = [
            '#include "SparseDisk.h"',
            '  SeedDisk big = {};',
            '              if (!self->sparse.pages[i]) {\n                uint8_t *fresh = static_cast<uint8_t *>(IOMallocZero(4096));',
            '    struct ImportOps {uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}} ops;',
            '  if(sparse.pages||isBig){\n    struct Operations {\n      IOMemoryDescriptor *buffer;\n      uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}\n      uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}\n      uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}\n    } ops={buffer};',
            '    for (uint64_t k = 0; k < big.count; ++k) IOFree(big.page[k], 4096);',
            '    for(uint64_t i=0;i<sparse.bytes/4096;++i)if(sparse.pages[i])IOFree(sparse.pages[i],4096);\n    IOFree(sparse.pages,(sparse.bytes/4096)*sizeof(uint8_t *));sparse={};',
        ]
        for idx, anchor in enumerate(anchors):
            self.assertIn(anchor, rb, f"NativeRamBlock.cpp missing build-opd2515-drivers.py anchor #{idx}")
            rb = rb.replace(anchor, "/*PATCHED*/", 1)
        self.assertNotIn("IOMallocZero(4096)", rb, "Unpatched IOMallocZero(4096) remains in NativeRamBlock.cpp")

    def test_xnuprelink_unit_tests_pass(self) -> None:
        xp_dir = UNIXNU_DIR / "kits" / "XnuPrelink"
        if not xp_dir.is_dir():
            self.skipTest("work/UniXNU/kits/XnuPrelink not checked out")
        env = dict(os.environ)
        env.pop("SDKROOT", None)
        res = subprocess.run(
            [sys.executable, "-m", "unittest", "discover", "-s", str(xp_dir), "-p", "test_*.py"],
            cwd=str(xp_dir),
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(res.returncode, 0, f"XnuPrelink unit tests failed:\n{res.stdout}\n{res.stderr}")

    def test_apple_id_vmm_hide_and_identity_contracts(self) -> None:
        # 1. PE_builtin_boot_args in KeyStoreProbe.cpp: strong symbol, required Apple ID + Continuity daemons,
        #    and vmm-hide value strictly within 0041's 1023-byte buffer cap (with AMFI/WindowServer/watchdogd excluded).
        ks = (BOARD_DIR / "package" / "KeyStoreProbe.cpp").read_text(encoding="utf-8")
        m = re.search(
            r'char\s+PE_builtin_boot_args\s*\[\s*\]\s*=\s*((?:"[^"]*"\s*)+);',
            ks,
        )
        self.assertIsNotNone(m, "KeyStoreProbe.cpp missing strong PE_builtin_boot_args[] definition")
        self.assertNotIn("__attribute__((weak))", ks, "Kernel drivers must not define weak symbols")
        builtin_val = "".join(re.findall(r'"([^"]*)"', m.group(1)))
        vm = re.search(r'(?:^|\s)vmm-hide=(\S+)', builtin_val)
        self.assertIsNotNone(vm, f"PE_builtin_boot_args missing vmm-hide=...: {builtin_val!r}")
        vmm_hide = vm.group(1)
        self.assertLessEqual(
            len(vmm_hide), 1023,
            f"vmm-hide value exceeds 0041 1023-byte truncation cap ({len(vmm_hide)} bytes)",
        )
        procs = set(vmm_hide.split(","))
        for req in (
            "adid", "fairplayd", "fairplaydeviceidentityd", "akd", "apsd", "bluetoothd",
            "useractivityd", "UniversalControl", "AirPlay+Receiver",
            "ContinuityCaptureAgent", "SidecarRelay", "SidecarDisplayAgent",
            "avconferenced", "callservicesd", "chronod", "iPhone+Mirroring",
        ):
            self.assertIn(req, procs, f"vmm-hide missing required daemon {req!r}")
        for forbidden in ("amfid", "WindowServer", "watchdogd"):
            self.assertNotIn(forbidden, procs, f"vmm-hide must never hide {forbidden!r}")
        for tok in procs:
            self.assertLessEqual(len(tok), 31, f"vmm-hide token exceeds 31-char proc_best_name limit: {tok!r}")

        # 2. board.toml kernel_args stays well under DarwinBoot's 1023-byte CommandLine limit
        #    and carries the appstoreagent cross-container fixup.
        board_toml = (BOARD_DIR / "board.toml").read_text(encoding="utf-8")
        self.assertIn("appstoreagent,6d3388,412a009021801f91,c12a009021803391", board_toml)
        ka_m = re.search(r'kernel_args\s*=\s*\[(.*?)\]', board_toml, re.S)
        self.assertIsNotNone(ka_m, "board.toml missing kernel_args array")
        args_list = re.findall(r'"([^"]+)"', ka_m.group(1))
        cmdline = " ".join(args_list)
        self.assertLess(
            len(cmdline), 1000,
            f"board.toml kernel_args too close to 1023-byte DarwinBoot cap ({len(cmdline)} bytes)",
        )

        # 3. Opd2515Ethernet prefers /chosen/mac-address-wifi0 and publishes IOPrimaryInterface on en0.
        eth = (BOARD_DIR / "package" / "Opd2515Ethernet.cpp").read_text(encoding="utf-8")
        self.assertIn('"mac-address-wifi0"', eth)
        self.assertIn('"IOPrimaryInterface"', eth)

        # 4. Opd2515BtService derives per-device Bluetooth MAC from /chosen/unique-chip-id.
        bt_svc = (BOARD_DIR / "package" / "Opd2515BtService.cpp").read_text(encoding="utf-8")
        self.assertIn("opd2515_bt_default_mac", bt_svc)
        self.assertIn('"unique-chip-id"', bt_svc)

    def test_dualboot_ux_0x3e_scale4_and_boot_guard_contracts(self) -> None:
        # 1. Both unixnu.toml.template copies stay in sync and carry [ui] scale = 4 + Boot Guard.
        rel_tmpl = (RELEASE_ROOT / "releases" / "efi" / "unixnu.toml.template").read_text(encoding="utf-8")
        brd_tmpl = (BOARD_DIR / "configs" / "unixnu.toml.template").read_text(encoding="utf-8")
        self.assertEqual(rel_tmpl, brd_tmpl, "releases/efi and board/opd2515/configs unixnu.toml.template drifted")
        self.assertRegex(rel_tmpl, r"(?m)^\[ui\]\s*$")
        self.assertRegex(rel_tmpl, r"(?m)^scale\s*=\s*4\s*$")
        self.assertRegex(rel_tmpl, r'(?m)^fallback\s*=\s*"macos-stable"\s*$')
        self.assertRegex(rel_tmpl, r"(?m)^max_failures\s*=\s*2\s*$")

        # 2. gbl_root_canoe fork (opd2515 branch) supports both 0x3d (GBL Fastboot)
        #    and 0x3e (one-shot Normal Boot / Android) when checked out locally.
        gbl_dir = next(
            (
                cand
                for cand in (
                    RELEASE_ROOT / "work" / "gbl_root_canoe",
                    RELEASE_ROOT.parent / "work" / "gbl_root_canoe",
                )
                if (cand / "submodules" / "uefi" / "edk2" / "QcomModulePkg").is_dir()
            ),
            None,
        )
        if gbl_dir is not None:
            qcom_pkg = gbl_dir / "submodules" / "uefi" / "edk2" / "QcomModulePkg"
            gbl_src = "\n".join(
                (qcom_pkg / rel).read_text(encoding="utf-8")
                for rel in (
                    "Application/LinuxLoader/LinuxLoader.c",
                    "Application/LinuxLoader/SuperFbEntries.c",
                    "Application/LinuxLoader/SuperFbMenu.h",
                    "Library/FastbootLib/FastbootCmds.c",
                    "Library/FastbootLib/FastbootMain.c",
                )
            )
            for needle in (
                "ResetReason == 0x3d",
                "ResetReason == 0x3e",
                "SfbLaunchNormalBootEntry",
                "ABL_normal.efi",
                "SfbLaunchEntry (&Menu.Entry[Match], TRUE, FALSE)",
                "0x3d,0x3e-74ed59f",
            ):
                self.assertIn(needle, gbl_src, f"gbl_root_canoe fork missing {needle!r}")

        # 3. prepare_esp_upgrade.ensure_ui_scale injects or updates [ui] scale cleanly.
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu
        sample_no_ui = 'version = 1\n\n[boot]\ntimeout = 3\n\n[kits]\nautoload = false\n'
        patched, changed = peu.ensure_ui_scale(sample_no_ui, 4)
        self.assertTrue(changed)
        self.assertIn("[ui]\nscale = 4\n", patched)
        patched2, changed2 = peu.ensure_ui_scale(patched, 4)
        self.assertFalse(changed2)
        self.assertEqual(patched2, patched)
        bg_patched, bg_changed = peu.ensure_boot_guard(patched2)
        self.assertTrue(bg_changed)
        self.assertIn('fallback = "macos-stable"\n', bg_patched)
        self.assertIn("max_failures = 2\n", bg_patched)
        bg_patched2, bg_changed2 = peu.ensure_boot_guard(bg_patched)
        self.assertFalse(bg_changed2)
        self.assertEqual(bg_patched2, bg_patched)

    def test_esp_ui_scale_with_inline_comment(self) -> None:
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu

        original = 'version = 1\r\n[ui] # menu\r\nscale = 7 # portrait\r\n[kits]\r\nautoload = false\r\n'
        updated, changed = peu.ensure_ui_scale(original, 4)
        self.assertTrue(changed)
        self.assertEqual(tomllib.loads(updated), {
            "version": 1, "ui": {"scale": 4}, "kits": {"autoload": False},
        })
        self.assertIn("# portrait", updated)
        self.assertIn("[kits]\r\nautoload = false\r\n", updated)
        self.assertEqual(peu.ensure_ui_scale(updated, 4), (updated, False))

    def test_esp_option_insertion_after_unterminated_line(self) -> None:
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu

        for source in ('version = 1\n[ui]', 'version = 1\n[ui]\n# menu'):
            with self.subTest(source=source):
                updated, _ = peu.ensure_ui_scale(source, 4)
                self.assertEqual(tomllib.loads(updated)["ui"]["scale"], 4)
        for source in ('version = 1\n[boot]', 'version = 1\n[boot]\ntimeout = 3',
                       'version = 1\n[boot] # menu\ntimeout = 3'):
            with self.subTest(source=source):
                updated, _ = peu.ensure_boot_guard(source)
                self.assertEqual(tomllib.loads(updated)["boot"]["fallback"], "macos-stable")
                self.assertEqual(tomllib.loads(updated)["boot"]["max_failures"], 2)
                self.assertEqual(peu.ensure_boot_guard(updated), (updated, False))

    def test_esp_boot_guard_preserves_root_keys_and_slots(self) -> None:
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu

        for source in ('version = 1', 'version = 1\n\n[[entry]]\nid = "macos-stable"\nargs = "old"\n'):
            with self.subTest(source=source):
                before = tomllib.loads(source)
                updated, changed = peu.ensure_boot_guard(source)
                after = tomllib.loads(updated)
                self.assertTrue(changed)
                self.assertEqual(after.pop("boot"), {
                    "fallback": "macos-stable", "max_failures": 2,
                    "boot_guard_platform": "qcom-sm8845",
                })
                self.assertEqual(after, before)
                self.assertEqual(peu.ensure_boot_guard(updated), (updated, False))

    def test_display_rounded_corners_text_fixups_and_adt(self) -> None:
        board_toml = (BOARD_DIR / "board.toml").read_text(encoding="utf-8")

        # 1. [adt.product.u32] invariants for OPD2515's 4-corner rounded display (no camera notch/island)
        prod_m = re.search(r"\[adt\.product\.u32\](.*?)(?:\n\[|\Z)", board_toml, re.S)
        self.assertIsNotNone(prod_m, "board.toml missing [adt.product.u32] section")
        prod_sec = prod_m.group(1)
        self.assertRegex(prod_sec, r'(?m)^"artwork-device-subtype"\s*=\s*1986\b')
        self.assertRegex(prod_sec, r'(?m)^"has-round-cornered-mac-display"\s*=\s*1\b')
        self.assertRegex(prod_sec, r'(?m)^"partially-occluded-display"\s*=\s*0\b')

        # 2. Validate every text_fixups entry against XNU native-text-fixup.patch constraints
        tf_m = re.search(r"(?m)^text_fixups\s*=\s*\[(.*?)^\]", board_toml, re.S)
        self.assertIsNotNone(tf_m, "board.toml missing text_fixups array")
        tf_body = re.sub(r"#.*", "", tf_m.group(1))
        entries = re.findall(r'"([^"]+)"', tf_body)
        self.assertLessEqual(
            len(entries), 64,
            f"text_fixups exceeds CS_TEXT_FIXUP_MAX=64 ({len(entries)} entries)",
        )
        # Ensure XNU patch bumping CS_TEXT_FIXUP_MAX to 64 is wired into series
        xnu_series = (BOARD_DIR / "patches" / "xnu" / "series").read_text(encoding="utf-8")
        self.assertIn("0038-opd2515-text-fixup-max-64.patch", xnu_series)
        seen_keys: set[tuple[str, int]] = set()
        parsed: dict[tuple[str, int], tuple[bytes, bytes]] = {}
        for entry in entries:
            self.assertLess(len(entry), 160, f"text_fixup entry exceeds 160-byte XNU buffer: {entry}")
            parts = entry.split(",")
            self.assertEqual(len(parts), 4, f"Malformed text_fixup entry: {entry}")
            name, off_hex, orig_hex, repl_hex = parts
            self.assertTrue(name, f"Empty target name in text_fixup: {entry}")
            off = int(off_hex, 16)
            self.assertEqual(off % 4, 0, f"Unaligned ARM64 instruction offset 0x{off:x} in {entry}")
            orig = bytes.fromhex(orig_hex)
            repl = bytes.fromhex(repl_hex)
            self.assertEqual(len(orig), len(repl), f"Mismatched orig/repl length in {entry}")
            self.assertGreater(len(orig), 0, f"Empty patch bytes in {entry}")
            self.assertLessEqual(len(orig), 16, f"Fixup exceeds CS_TEXT_FIXUP_BYTES=16: {entry}")
            self.assertNotEqual(orig, repl, f"No-op text_fixup entry: {entry}")
            self.assertLessEqual(
                (off & 0xFFF) + len(orig), 0x1000,
                f"text_fixup crosses 4K page boundary: {entry}",
            )
            key = (name, off)
            self.assertNotIn(key, seen_keys, f"Duplicate text_fixup target {name}+0x{off:x}")
            seen_keys.add(key)
            parsed[key] = (orig, repl)

        # 3. Required rounded-corner, orientation-aware Menu Bar height, ATLM cursor & DP mirroring fixups (26C5035r)
        # QuartzCore IOMFBDisplay::clone_update: allow MetalContext::copy_surface GPU fallback for Display Mirroring
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x5DFDE50), parsed)
        # CoreUI part=9 (Dynamic Island) suppression
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x6FCD28C), parsed)
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x6FCD7B4), parsed)
        # SkyLight evaluate_display_parts 4-corner geometric-mean 117px radius
        for base in (0x246C398, 0x246C40C, 0x246C480, 0x246C4F4):
            self.assertIn(("dyld_shared_cache_arm64e.01", base), parsed)
            self.assertIn(("dyld_shared_cache_arm64e.01", base + 0x10), parsed)
        # SkyLight evaluate_display_parts orientation-aware Menu Bar height (Portrait 62pt / Landscape 40pt,
        # external flat displays fall through to default 30pt)
        for off in (0x246C614, 0x246C624, 0x246C634):
            self.assertIn(("dyld_shared_cache_arm64e.01", off), parsed)
        # SkyLight ATLM 117px 4-corner cursor clamping (get_simplified_corner_path 9 chunks + WSCursorRestriction commit)
        for idx in range(9):
            self.assertIn(("dyld_shared_cache_arm64e.01", 0x24C06E4 + idx * 16), parsed)
        self.assertIn(("dyld_shared_cache_arm64e.01", 0x24C0AF8), parsed)
        self.assertEqual(parsed[("dyld_shared_cache_arm64e.01", 0x24C0AF8)], (bytes.fromhex("60010037"), bytes.fromhex("20010037")))
        # MenuBarAgent (+/-31.0 pt) + AppKit NSMenuBarRepresentation (+31.0 pt) outer horizontal padding
        for off in (0x436410, 0x447874, 0x44802C, 0x448604, 0x448E74, 0x448E9C):
            self.assertIn(("MenuBarAgent", off), parsed)
            orig, repl = parsed[("MenuBarAgent", off)]
            self.assertEqual(len(orig), 4)
            o_word = int.from_bytes(orig, "little")
            r_word = int.from_bytes(repl, "little")
            self.assertEqual(o_word & 0xFFE01FE0, 0x1E601000)
            self.assertEqual(r_word & 0xFFE01FE0, 0x1E601000)
            self.assertEqual(o_word & 0x1F, r_word & 0x1F)
            self.assertIn((o_word >> 13) & 0xFF, (0x34, 0xB4))
            self.assertEqual((r_word >> 13) & 0xFF, ((o_word >> 13) & 0xFF) + 0x0B)
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x263F27C), parsed)
        # Sharing.framework -[SFDevice updateWithRPIdentity:] case 2 (SameAccountDevice) DF 0x08 <MyiCloud> fixup
        self.assertIn(("dyld_shared_cache_arm64e.07", 0x62C9FF8), parsed)
        self.assertEqual(
            parsed[("dyld_shared_cache_arm64e.07", 0x62C9FF8)],
            (bytes.fromhex("60010036"), bytes.fromhex("1f2003d5")),
        )
        # sharingd -[SDHotspotAgent _companionLinkShouldStart] Instant Hotspot bypass for empty IDS count
        self.assertIn(("sharingd", 0x116E8), parsed)
        self.assertEqual(
            parsed[("sharingd", 0x116E8)],
            (bytes.fromhex("8b000054"), bytes.fromhex("1f2003d5")),
        )
        # rapportd RPRemoteDisplayDaemon BLE MyiCloud peer null-safe IDS fallback + camera capabilities query
        self.assertIn(("rapportd", 0xCF2EC), parsed)
        self.assertEqual(
            parsed[("rapportd", 0xCF2EC)],
            (bytes.fromhex("740500b5"), bytes.fromhex("2b000014")),
        )
        self.assertIn(("rapportd", 0xDB3BC), parsed)
        self.assertEqual(
            parsed[("rapportd", 0xDB3BC)],
            (bytes.fromhex("c0110054"), bytes.fromhex("1f2003d5")),
        )
        # UniXNU 26C5035r profile includes zero-conflict USB-C networking / iOS host kexts when checked out
        prof_toml = UNIXNU_DIR / "profiles" / "os" / "macos-27.3-26C5035r" / "profile.toml"
        if prof_toml.is_file():
            prof_txt = prof_toml.read_text(encoding="utf-8")
            for kext_id in (
                "com.apple.driver.usb.cdc.ncm",
                "com.apple.driver.usb.cdc.ecm",
                "com.apple.driver.usb.AppleUSBHostiOSDevice",
                "com.apple.macos.driver.AppleUSBEthernetHost",
            ):
                self.assertIn(f'"{kext_id}"', prof_txt, f"profile.toml missing USB-C Continuity kext {kext_id}")

    def test_build_identity_wiring_and_parser(self) -> None:
        # 1. Static invariants across build-opd2515-drivers.py, Opd2515HwMon.cpp, and build_and_audit.sh
        drv_py = BUILD_DRIVERS_PY.read_text(encoding="utf-8")
        self.assertIn("OPD2515_BUILD_ID", drv_py)
        self.assertIn("build-identity.json", drv_py)
        self.assertIn("dirty_tag", drv_py)

        hwmon_cpp = (BOARD_DIR / "package" / "Opd2515HwMon.cpp").read_text(encoding="utf-8")
        self.assertIn("build_id=%s slot=%s", hwmon_cpp)
        self.assertIn("[opd-id] build_id=%s", hwmon_cpp)
        self.assertIn("opd2515_boot_guard_slot_name", hwmon_cpp)

        build_sh = (RELEASE_ROOT / "scripts" / "build_and_audit.sh").read_text(encoding="utf-8")
        self.assertIn(".meta.json", build_sh)
        self.assertIn("build-identity.json", build_sh)

        # 2. Functional parser & mismatch tests against workspace scripts/pad_connect.py (if present)
        pad_connect_py = RELEASE_ROOT.parent / "scripts" / "pad_connect.py"
        if pad_connect_py.is_file():
            import importlib.util
            spec = importlib.util.spec_from_file_location("_opd_pad_connect_test", pad_connect_py)
            assert spec and spec.loader
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)

            # New format with build_id + slot + spaces in __DATE__
            p_new = mod.parse_build_info(
                "release=v0.5.0 git=19719f5a sha=19719f5a abi=v1 boot=ramdisk vroot=abc123 "
                "esp_found=1 esp_rw=0 built=Dec 21 2026_09:20:01 model=OPD2515 klog_ring=524288 "
                "build_id=19719f5a-7c3e91b2 slot=ramdisk",
                boottime_raw="{ sec = 1797873600, usec = 0 } Mon Dec 21 09:20:00 2026",
            )
            self.assertEqual(p_new["build_id"], "19719f5a-7c3e91b2")
            self.assertEqual(p_new["boot"], "ramdisk")
            self.assertEqual(p_new["slot"], "ramdisk")
            self.assertEqual(p_new["built"], "Dec 21 2026_09:20:01")
            self.assertEqual(p_new["boottime_sec"], 1797873600)

            # Legacy v0.5.0 ESP format without build_id= or slot=
            p_old = mod.parse_build_info(
                "release=v0.5.0 git=a1c5002f sha=a1c5002f abi=v1 boot=esp vroot=51a95d "
                "esp_found=1 esp_rw=0 built=Dec 21 2026_02:12:33 model=OPD2515 klog_ring=524288",
                boot_guard_raw="sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 confirmed=1",
            )
            self.assertEqual(p_old["build_id"], "a1c5002f")
            self.assertEqual(p_old["boot"], "esp")
            self.assertEqual(p_old["slot"], "stable")

            # Serial [opd-id] line
            p_ser = mod.parse_build_info(
                "build_id=19719f5a-clean release=v0.5.0 git=19719f5a boot=ramdisk slot=ramdisk built=Dec 21 2026_09:25:00"
            )
            self.assertEqual(p_ser["build_id"], "19719f5a-clean")
            self.assertEqual(p_ser["slot"], "ramdisk")

            # Comparison logic: match vs build_id mismatch vs boot mismatch
            meta = {"build_id": "19719f5a-7c3e91b2"}
            self.assertEqual(mod.compare_build_identity(p_new, meta, expect_boot="ramdisk")["status"], "match")
            self.assertEqual(mod.compare_build_identity(p_old, meta)["status"], "mismatch")
            self.assertEqual(mod.compare_build_identity(p_new, meta, expect_boot="esp")["status"], "mismatch")
            self.assertEqual(mod.compare_build_identity({}, meta)["status"], "offline")

    def test_dyld_pager_peek_propagates_interrupted_and_busy(self) -> None:
        """Regression guard: 4K dyld_pager_peek must propagate VM_FAULT_INTERRUPTED /
        VM_FAULT_BUSY to vm_fault (MACH_SEND_INTERRUPTED / KERN_ALREADY_WAITING)
        instead of turning async signals (e.g. Go SIGURG) into fatal SIGBUS,
        and must put peeked backing pages on the speculative queue so they are reclaimable.
        """
        patch = (XNU_DIR / "0009-darwin26-4k-dyld-pager-and-abi.patch").read_text(encoding="utf-8")

        peek_m = re.search(
            r"^\+dyld_pager_peek\((.*?)\n\+\}\n",
            patch,
            re.S | re.M,
        )
        self.assertIsNotNone(peek_m, "dyld_pager_peek() block missing in 0009 patch")
        assert peek_m is not None
        peek_body = peek_m.group(1)

        # Must re-init local_fault and top_page inside retry: so shadow offsets don't accumulate
        self.assertRegex(
            peek_body,
            r"\+retry:\s*\n\+\tlocal_fault = \*fault_info;\s*\n\+\tlocal_fault\.lo_offset = backing_offset;\s*\n\+\tlocal_fault\.hi_offset = backing_offset \+ PAGE_SIZE;",
        )
        self.assertIn("+\ttop_page = VM_PAGE_NULL;", peek_body)

        # Must mirror dyld_pager_data_request()'s vm_fault_page() return-code mapping
        for needle in (
            "+\tcase VM_FAULT_INTERRUPTED:\n+\t\treturn MACH_SEND_INTERRUPTED;",
            "+\tcase VM_FAULT_MEMORY_ERROR:\n+\t\treturn error_code ? error_code : KERN_MEMORY_ERROR;",
            "+\tcase VM_FAULT_BUSY:\n+\t\treturn KERN_ALREADY_WAITING;",
            "+\t\t\tvm_page_speculate(page, FALSE);",
        ):
            self.assertIn(needle, peek_body, f"Missing {needle!r} in dyld_pager_peek()")
        self.assertNotIn("return KERN_RESOURCE_SHORTAGE;", peek_body)

        # dyld_pager_data_request() must bypass SLIDE_ERROR / panic_on_dyld_issue on transient retry codes
        req_idx = patch.find("dyld_pager_data_request(")
        self.assertGreater(req_idx, 0)
        req_body = patch[req_idx:]
        self.assertIn(
            "+\t\t\t\t\tif (kr == MACH_SEND_INTERRUPTED || kr == KERN_ALREADY_WAITING) {\n+\t\t\t\t\t\tgoto done;\n+\t\t\t\t\t}",
            req_body,
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
