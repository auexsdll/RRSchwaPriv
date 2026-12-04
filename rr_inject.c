/* rr_inject.c - load the item agent through the kernel transport.
 *
 * The game denies OpenProcess / VirtualAllocEx / WriteProcessMemory /
 * CreateRemoteThread with ERROR_ACCESS_DENIED, and its thread-context IOCTL
 * cannot be used for a return-address hijack. The mapped WmPort driver exposes
 * WM_IO_ALLOC, WM_IO_WRITE, WM_IO_PROTECT and WM_IO_EXEC, so this loader writes
 * the DLL path into the target and asks the driver to create a thread there at
 * LoadLibraryA with the path in RCX. The game's own loader maps the DLL.
 *
 * What the game's protection reacts to (observed kicks):
 *   - writing executable pages into the game (PAGE_EXECUTE_* allocations),
 *   - redirecting the engine's timing imports (Sleep, GetTickCount*,
 *     QueryPerformanceCounter, GetSystemTimeAsFileTime, GetCurrentThreadId),
 *   - a thread that starts at an address no module owns (Control Flow Guard
 *     rejects that with 0xC0000005).
 * So the primary path allocates no executable memory at all and starts the
 * thread at an exported function that is a valid CFG target. The IAT
 * redirection is opt-in only (RR_IAT_FALLBACK=1 or iat_fallback=1 in the ini)
 * and is off by default because it is the fingerprint that got players kicked.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rr_mem.h"
#include "rr_inject.h"

#define FLAG_OFF        0x000u
#define PATH_OFF        0x010u
#define PATH_CAP        0x220u
#define STUB_OFF        0x240u
#define STUB_STRIDE     0x100u   /* build_iat_stub emits ~154 bytes; 128 overflowed */
#define MAX_HOOKS       8
#define IMAGE_SIZE      (STUB_OFF + STUB_STRIDE * MAX_HOOKS)
#define NAME_CAP        300u

#define PAGE_READWRITE_REMOTE 0x04u
#define PAGE_RWX_REMOTE       0x40u

/* IAT fallback is opt-in: see the file comment. */
static int g_iat_fallback = 0;

void rr_inject_set_iat_fallback(int on) { g_iat_fallback = on ? 1 : 0; }
int  rr_inject_iat_fallback(void) { return g_iat_fallback; }

static int env_flag(const char* name) {
    const char* v = getenv(name);
    if (!v || !*v) return 0;
    return !(v[0] == '0' && v[1] == 0);
}

typedef struct {
    uint64_t iat;
    uint64_t original;
    char name[64];
} RR_HOOK;

static void ilogf(const char* fmt, ...) {
    FILE* f = fopen("inject.log", "a");
    if (!f) return;
    fprintf(f, "%lu ", (unsigned long)GetTickCount());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static void put32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static void put64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static const char* module_name(const char* path) {
    const char* name = strrchr(path, '\\');
    if (!name) name = strrchr(path, '/');
    return name ? name + 1 : path;
}

static int user_addr(uint64_t v) {
    return v > 0x10000u && v < 0x0000800000000000ULL;
}

static int read_cstr(uint64_t va, char* out, size_t cap);

/* Resolve an export from a module *inside the target process* by walking its
 * PE export directory through the kernel reader. Deriving the address from the
 * local GetProcAddress result is unsafe: LoadLibraryA can be a forwarder that
 * resolves into another DLL, and the two processes need not map system DLLs at
 * identical bases. */
uint64_t rr_export_va(uint64_t base, const char* name) {
    uint32_t lfanew = 0, sig = 0, magic = 0, opt_size = 0;
    uint32_t dir[2] = {0, 0};
    if (!base) return 0;
    if (!rr_read(base + 0x3C, &lfanew, 4) || lfanew < 0x40 || lfanew > 0x10000) return 0;
    if (!rr_read(base + lfanew, &sig, 4) || sig != 0x00004550u) return 0;
    if (!rr_read(base + lfanew + 0x14, &opt_size, 2) || opt_size < 0x70) return 0;
    uint64_t opt = base + lfanew + 0x18;
    if (!rr_read(opt, &magic, 2) || magic != 0x020Bu) return 0; /* PE32+ only */
    if (!rr_read(opt + 0x70, dir, sizeof(dir)) || !dir[0] || !dir[1]) return 0;

    uint32_t nfunc = 0, nnames = 0, afunc = 0, aname = 0, aord = 0;
    if (!rr_read(base + dir[0] + 0x14, &nfunc, 4) || !nfunc) return 0;
    if (!rr_read(base + dir[0] + 0x18, &nnames, 4) || !nnames) return 0;
    if (!rr_read(base + dir[0] + 0x1C, &afunc, 4) || !afunc) return 0;
    if (!rr_read(base + dir[0] + 0x20, &aname, 4) || !aname) return 0;
    if (!rr_read(base + dir[0] + 0x24, &aord, 4) || !aord) return 0;

    for (uint32_t i = 0; i < nnames && i < 4096; ++i) {
        uint32_t nrva = 0;
        if (!rr_read(base + aname + (uint64_t)i * 4u, &nrva, 4) || !nrva) continue;
        char got[64];
        if (!read_cstr(base + nrva, got, sizeof(got)) || strcmp(got, name)) continue;
        uint16_t ord = 0;
        if (!rr_read(base + aord + (uint64_t)i * 2u, &ord, 2) || ord >= nfunc) return 0;
        uint32_t frva = 0;
        if (!rr_read(base + afunc + (uint64_t)ord * 4u, &frva, 4) || !frva) return 0;
        uint64_t va = base + frva;
        return user_addr(va) ? va : 0;
    }
    return 0;
}

static uint64_t load_library_in(uint32_t pid) {
    uint64_t base = 0;
    uint32_t size = 0;
    (void)pid;
    if (!rr_module("kernel32.dll", &base, &size) || !base) return 0;
    uint64_t va = rr_export_va(base, "LoadLibraryA");
    ilogf("[kexec] target kernel32=%016llX size=%u LoadLibraryA=%016llX",
          (unsigned long long)base, size, (unsigned long long)va);
    return va;
}

static int read_cstr(uint64_t va, char* out, size_t cap) {
    uint8_t buf[128];
    size_t used = 0;
    while (used + 1 < cap) {
        size_t chunk = sizeof(buf);
        if (chunk > cap - used - 1) chunk = cap - used - 1;
        if (!rr_read(va + used, buf, chunk)) { out[0] = 0; return 0; }
        for (size_t i = 0; i < chunk; ++i) {
            if (!buf[i]) {
                memcpy(out + used, buf, i);
                out[used + i] = 0;
                return 1;
            }
        }
        memcpy(out + used, buf, chunk);
        used += chunk;
    }
    out[cap - 1] = 0;
    return 0;
}

static int dll_wanted(const char* name, int relaxed) {
    if (relaxed) return 1;
    return !_stricmp(name, "kernel32.dll") || !_stricmp(name, "kernelbase.dll") ||
           !_stricmp(name, "user32.dll")   || !_stricmp(name, "winmm.dll") ||
           !_stricmp(name, "ntdll.dll") ||
           !_strnicmp(name, "api-ms-", 7) || !_strnicmp(name, "ext-ms-", 7);
}

static int func_wanted(const char* name) {
    static const char* names[] = {
        "QueryPerformanceCounter", "GetTickCount", "GetTickCount64",
        "timeGetTime", "Sleep", "GetSystemTimeAsFileTime",
        "GetCurrentThreadId", "GetCurrentProcessId",
        "GetModuleHandleA", "GetModuleHandleW"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        if (!strcmp(name, names[i])) return 1;
    return 0;
}

/* Parse a module's PE import table from target memory and collect writable
 * IAT slots. First pass prefers APIs the engine calls every frame; if this
 * build imports none of them, a second pass accepts any resolved import. */
static int find_iat_hooks_impl(uint64_t base, const char* label,
                               RR_HOOK* hooks, int max, int relaxed) {
    int count = 0, shown = 0;
    uint32_t lfanew = 0, signature = 0;
    uint16_t magic = 0;
    uint32_t dir[2] = {0, 0};

    if (!base) { ilogf("[iat] %s: no base", label); return 0; }
    if (!rr_read(base + 0x3C, &lfanew, 4) || lfanew < 0x40 || lfanew > 0x10000) {
        ilogf("[iat] %s: bad e_lfanew", label); return 0;
    }
    if (!rr_read(base + lfanew, &signature, 4) || signature != 0x00004550u) {
        ilogf("[iat] %s: bad PE signature", label); return 0;
    }
    if (!rr_read(base + lfanew + 0x18, &magic, 2) || magic != 0x020Bu) {
        ilogf("[iat] %s: not PE32+ (magic=%04X)", label, magic); return 0;
    }
    /* OptionalHeader64.DataDirectory[1] = Import. DataDirectory starts at
     * OptionalHeader+0x70, so index 1 is at +0x78 (not +0x80, which is the
     * resource directory). */
    if (!rr_read(base + lfanew + 0x18 + 0x78, dir, sizeof(dir)) || !dir[0]) {
        ilogf("[iat] %s: no import directory", label); return 0;
    }
    ilogf("[iat] %s base=%016llX lfanew=%X import=%X relaxed=%d",
          label, (unsigned long long)base, lfanew, dir[0], relaxed);

    for (int d = 0; d < 64; ++d) {
        uint32_t desc[5] = {0};
        if (!rr_read(base + dir[0] + (uint32_t)d * 20u, desc, sizeof(desc))) break;
        if (!desc[0] && !desc[1] && !desc[2] && !desc[3] && !desc[4]) break;
        char dll[128] = {0};
        read_cstr(base + desc[3], dll, sizeof(dll));
        if (!dll_wanted(dll, relaxed)) {
            ilogf("[iat] %s: skip dll '%s'", label, dll);
            continue;
        }

        /* Only the name table (OriginalFirstThunk) holds import-by-name RVAs.
         * Using the IAT when that table is absent yields resolved addresses, so
         * base+IAT only ever produces garbage names; skip those descriptors. */
        if (!desc[0]) {
            ilogf("[iat] %s: dll '%s' has no name table", label, dll);
            continue;
        }
        uint32_t thunk_rva = desc[0];
        uint32_t iat_rva = desc[4];
        if (!thunk_rva || !iat_rva) {
            ilogf("[iat] %s: dll '%s' has no thunk/iat", label, dll);
            continue;
        }
        ilogf("[iat] %s: dll '%s' thunk=%X iat=%X", label, dll, thunk_rva, iat_rva);

        for (int k = 0; k < 2048 && count < max; ++k) {
            uint64_t thunk = 0;
            if (!rr_read(base + thunk_rva + (uint32_t)k * 8u, &thunk, 8) || !thunk) break;
            if (thunk & 0x8000000000000000ULL) continue; /* ordinal import */
            char hintname[NAME_CAP];
            if (!read_cstr(base + thunk, hintname, sizeof(hintname))) continue;
            const char* name = hintname + 2; /* IMAGE_IMPORT_BY_NAME.Hint */
            if (!relaxed && !func_wanted(name)) {
                if (shown++ < 12) ilogf("[iat] %s: '%s' not a preferred API", label, name);
                continue;
            }
            uint64_t iat = base + iat_rva + (uint32_t)k * 8u;
            uint64_t original = 0;
            if (!rr_read(iat, &original, 8) || !user_addr(original)) {
                if (shown++ < 12) ilogf("[iat] %s: '%s' IAT unresolved", label, name);
                continue;
            }
            RR_HOOK* h = &hooks[count++];
            h->iat = iat;
            h->original = original;
            strncpy_s(h->name, sizeof(h->name), name, sizeof(h->name) - 1);
            ilogf("IAT %s!%s slot=%016llX original=%016llX (%s)",
                  dll, name, (unsigned long long)iat,
                  (unsigned long long)original, label);
        }
    }
    ilogf("[iat] %s: %d hook slot(s)", label, count);
    return count;
}

static int find_iat_hooks(uint64_t base, const char* label,
                          RR_HOOK* hooks, int max) {
    /* No relaxed second pass: hooking arbitrary imports (whatever happens to be
     * resolved there) is both unpredictable and exactly what a protected game
     * rejects. Only the timing/thread APIs the engine calls every frame. */
    return find_iat_hooks_impl(base, label, hooks, max, 0);
}

/* One stub per IAT slot. All volatile integer and XMM argument registers are
 * preserved around LoadLibraryA, then control jumps to the original API with
 * the caller's return address still on the stack. */
static size_t build_iat_stub(uint8_t* p, uint64_t code_va, uint64_t flag_va,
                             uint64_t path_va, uint64_t load, uint64_t original) {
    size_t o = 0;
#define B(x) (p[o++] = (uint8_t)(x))
    B(0x50); B(0x51); B(0x52);             /* push rax, rcx, rdx */
    B(0x41); B(0x50); B(0x41); B(0x51);    /* push r8, r9 */
    B(0x41); B(0x52); B(0x41); B(0x53);    /* push r10, r11 */
    B(0x53);                               /* push rbx */
    /* Eight pushes leave rsp at the same 8-mod-16 alignment as on entry.
     * Subtract 88h (not 80h) so rsp is 16-byte aligned for the LoadLibraryA
     * call; 20h is its shadow space, the next 60h holds the saved XMM regs. */
    B(0x48); B(0x83); B(0xEC); B(0x88);    /* sub rsp,88h */

    for (int n = 0; n < 6; ++n) {           /* movdqu [rsp+20h+10h*n], xmmN */
        B(0xF3); B(0x0F); B(0x7F);          /* 7F = store, 6F = load */
        B((uint8_t)(0x40 | (n << 3) | 0x04)); B(0x24); B((uint8_t)(0x20 + 16 * n));
    }

    size_t cmp_off = o;
    B(0x80); B(0x3D);
    put32(p + o, (uint32_t)(int32_t)(flag_va - (code_va + o + 5))); o += 4;
    B(0x00);                               /* cmp byte ptr [rip+flag],0 */
    size_t jne_off = o;
    B(0x75); B(0x00);                      /* jne skip (rel8 patched below) */

    size_t set_off = o;
    B(0xC6); B(0x05);
    put32(p + o, (uint32_t)(int32_t)(flag_va - (code_va + o + 5))); o += 4;
    B(0x01);                               /* mov byte ptr [rip+flag],1 */

    B(0x48); B(0xB9); put64(p + o, path_va); o += 8; /* mov rcx,path */
    B(0x48); B(0xB8); put64(p + o, load);   o += 8; /* mov rax,LoadLibraryA */
    B(0xFF); B(0xD0);                      /* call rax */

    size_t skip = o;
    p[jne_off + 1] = (uint8_t)(skip - (jne_off + 2));
    (void)set_off;

    for (int n = 0; n < 6; ++n) {           /* movdqu xmmN,[rsp+20h+10h*n] */
        B(0xF3); B(0x0F); B(0x6F);
        B((uint8_t)(0x40 | (n << 3) | 0x04)); B(0x24); B((uint8_t)(0x20 + 16 * n));
    }
    B(0x48); B(0x83); B(0xC4); B(0x88);    /* add rsp,88h */
    B(0x5B);                               /* pop rbx */
    B(0x41); B(0x5B); B(0x41); B(0x5A);    /* pop r11, r10 */
    B(0x41); B(0x59); B(0x41); B(0x58);    /* pop r9, r8 */
    B(0x5A); B(0x59); B(0x58);             /* pop rdx, rcx, rax */
    B(0x48); B(0xB8); put64(p + o, original); o += 8; /* mov rax,original */
    B(0xFF); B(0xE0);                      /* jmp rax */
    while (o < STUB_STRIDE) B(0x90);
#undef B
    return o;
}

/* Small x64 stub that calls fn(rcx) with a guaranteed 16-byte aligned stack
 * and a real frame, then parks the thread in Sleep(INFINITE) forever.
 *
 * The park is mandatory. RtlCreateUserThread starts the thread at an address
 * directly, bypassing LdrInitializeThunk, so the new thread has no loader
 * thread state. Returning from LoadLibraryA makes the thread run
 * LdrShutdownThread, which dereferences an uninitialised activation-context
 * frame and takes the whole process down with an access violation inside
 * ntdll (observed: RtlActivateActivationContextUnsafeFast, NULL write).
 * Blocking in Sleep touches no loader structure, so the thread can stay alive
 * for the rest of the session at no CPU cost. */
static size_t build_call_stub(uint8_t* p, uint64_t fn, uint64_t sleep_fn) {
    size_t o = 0;
#define B(x) (p[o++] = (uint8_t)(x))
    B(0x55);                               /* push rbp                  */
    B(0x48); B(0x89); B(0xE5);             /* mov rbp,rsp               */
    B(0x48); B(0x83); B(0xE4); B(0xF0);    /* and rsp,-16               */
    B(0x48); B(0x83); B(0xEC); B(0x20);    /* sub rsp,20h (shadow)      */
    B(0x48); B(0xB8); put64(p + o, fn); o += 8; /* mov rax,fn           */
    B(0xFF); B(0xD0);                      /* call rax                  */
    if (sleep_fn) {
        B(0x48); B(0xB8); put64(p + o, sleep_fn); o += 8; /* mov rax,Sleep */
        /* park: mov rcx,-1 ; call rax ; jmp park */
        B(0x48); B(0xC7); B(0xC1); B(0xFF); B(0xFF); B(0xFF); B(0xFF);
        B(0xFF); B(0xD0);
        B(0xEB); B(0xF5);
    } else {
        B(0xEB); B(0xFE);                  /* jmp $ (falls back to spin) */
    }
#undef B
    return o;
}

/* Kernel path: allocate the full DLL path in the target with PAGE_READWRITE
 * (never executable), write it with the driver, then have the driver create a
 * thread there. Two attempts:
 *
 *   1. start the thread directly at kernel32!LoadLibraryA. That address is a
 *      valid Control Flow Guard target because a loaded module owns it, and no
 *      executable page exists in the game at all.
 *   2. if the loader faults on a raw thread entry (some Unity builds do), a
 *      stub that only aligns the stack is used. It needs one RX page.
 *
 * The thread exit code is the low half of the HMODULE LoadLibraryA returns. */
static int remote_exec_ok(uint32_t pid, uint64_t start, uint64_t arg, uint32_t* out_code) {
    long st = -1;
    uint32_t code = 0;
    int started = rr_drv_exec_remote(pid, start, arg, 6000u, &code, &st);
    ilogf("[kexec] exec start=%016llX started=%d status=%08lX exit=%08lX",
          (unsigned long long)start, started, (unsigned long)st, (unsigned long)code);
    if (out_code) *out_code = code;

    /* STATUS_TIMEOUT (0x102) means the thread was created and is still alive.
     * Our stubs end in an infinite Sleep, so a timeout is the expected result
     * of a successful load, not a failure: the driver only reports it when the
     * old TIMEOUT->SUCCESS normalisation is missing from the mapped image.
     * Treat it as "started" and let the caller verify the module list. */
    if (!started && (uint32_t)st == 0x00000102u) started = 1;

    if (!started) return 0;
    if (code == 0xC0000005u || code == 0x80004005u) return 0;
    return 1;
}

static int agent_loaded(const char* loaded_name) {
    uint64_t base = 0;
    uint32_t size = 0;
    int ok = rr_module(loaded_name, &base, &size) && base;
    ilogf("[kexec] agent base=%016llX loaded=%d",
          (unsigned long long)base, ok);
    return ok;
}

static int inject_via_kernel_exec(uint32_t pid, const char* dll_path, const char* loaded_name) {
    uint64_t load = load_library_in(pid);
    if (!load) {
        ilogf("[kexec] LoadLibraryA address unavailable");
        return 0;
    }
    char full[MAX_PATH * 2];
    DWORD n = GetFullPathNameA(dll_path, (DWORD)sizeof(full), full, NULL);
    if (!n || n >= sizeof(full)) return 0;
    size_t len = strlen(full) + 1;

    uint64_t remote = 0;
    if (!rr_drv_alloc_remote(pid, 0x1000, PAGE_READWRITE_REMOTE, &remote)) {
        ilogf("[kexec] driver allocation failed");
        return 0;
    }
    if (!rr_write_pid(pid, remote, full, len)) {
        ilogf("[kexec] path write failed");
        return 0;
    }
    {
        char check[512] = {0};
        if (len <= sizeof(check) && rr_read(remote, check, len) && !strcmp(check, full))
            ilogf("[kexec] path verified at %016llX", (unsigned long long)remote);
        else {
            ilogf("[kexec] path verification FAILED at %016llX", (unsigned long long)remote);
            return 0;
        }
    }
    {
        uint8_t pro[8] = {0};
        if (rr_read(load, pro, sizeof(pro)))
            ilogf("[kexec] load bytes %02X %02X %02X %02X %02X %02X",
                  pro[0], pro[1], pro[2], pro[3], pro[4], pro[5]);
        else
            ilogf("[kexec] load address unreadable %016llX", (unsigned long long)load);
    }

    /* Single path: an executable stub that loads the DLL and then parks the
     * thread. Starting the thread directly at LoadLibraryA is never used: the
     * return from the loader would run LdrShutdownThread on a thread that never
     * went through LdrInitializeThunk and kill the process. */
    uint64_t sleep_fn = 0;
    {
        uint64_t kb = 0; uint32_t kbsize = 0;
        if (rr_module("kernel32.dll", &kb, &kbsize) && kb)
            sleep_fn = rr_export_va(kb, "Sleep");
        ilogf("[kexec] target Sleep=%016llX", (unsigned long long)sleep_fn);
    }

    uint64_t stub = 0;
    if (!rr_drv_alloc_remote(pid, 0x1000, PAGE_RWX_REMOTE, &stub)) {
        ilogf("[kexec] stub allocation failed");
        return 0;
    }
    /* Teshis: RR_PARK_ONLY=1 ise stub LoadLibraryA yerine yalnizca Sleep
     * cagirir. Boylece "surec yeni thread'i mi sevmiyor, yoksa yeni thread
     * icinde yukleyiciyi mi sevmiyor" sorusu ayrilir. */
    if (env_flag("RR_PARK_ONLY")) {
        ilogf("[kexec] RR_PARK_ONLY: LoadLibraryA atlandi, stub yalnizca park edecek");
        load = sleep_fn;
    }
    uint8_t codebuf[64] = {0};
    size_t code_len = build_call_stub(codebuf, load, sleep_fn);
    if (!rr_write_pid(pid, stub, codebuf, code_len)) {
        ilogf("[kexec] stub write failed");
        return 0;
    }
    {
        uint8_t check[64] = {0};
        if (!rr_read(stub, check, code_len) || memcmp(check, codebuf, code_len)) {
            ilogf("[kexec] stub verification FAILED at %016llX", (unsigned long long)stub);
            return 0;
        }
        ilogf("[kexec] stub verified at %016llX (%u bytes)", (unsigned long long)stub,
              (unsigned)code_len);
    }
    uint32_t code = 0;
    if (remote_exec_ok(pid, stub, remote, &code) && agent_loaded(loaded_name)) {
        ilogf("[kexec] agent loaded via parked stub");
        return 1;
    }
    ilogf("[kexec] parked stub failed (exit=%08lX)", (unsigned long)code);
    return 0;
}

/* APC yolu: var olan thread'lerden birine user APC kuyruklar ve o APC
 * LoadLibraryA'yi cagirir. Yeni thread yok, yeni calistirilabilir sayfa yok.
 *
 * Bu, surec korumalarinin (yeni thread ve ayrilmis sayfa reddi) devrede oldugu
 * oyunlarda calisan tek yoldur: APC, hedef thread'in kendi yukleyici
 * baglaminda, kernel'den kullanici moduna donusunde teslim edilir. */
static int inject_via_apc(uint32_t pid, const char* dll_path, const char* loaded_name) {
    uint64_t load = load_library_in(pid);
    if (!load) {
        ilogf("[apc] LoadLibraryA address unavailable");
        return 0;
    }

    char full[MAX_PATH * 2];
    DWORD n = GetFullPathNameA(dll_path, (DWORD)sizeof(full), full, NULL);
    if (!n || n >= sizeof(full)) return 0;
    size_t len = strlen(full) + 1;
    if (len > PATH_CAP) { ilogf("[apc] path too long"); return 0; }

    uint64_t remote = 0;
    if (!rr_drv_alloc_remote(pid, 0x1000, PAGE_READWRITE_REMOTE, &remote)) {
        ilogf("[apc] path allocation failed");
        return 0;
    }
    if (!rr_write_pid(pid, remote, full, len)) {
        ilogf("[apc] path write failed");
        return 0;
    }
    {
        char check[PATH_CAP];
        if (!rr_read(remote, check, len) || strcmp(check, full)) {
            ilogf("[apc] path verification FAILED at %016llX", (unsigned long long)remote);
            return 0;
        }
    }
    ilogf("[apc] LoadLibraryA=%016llX path=%016llX", (unsigned long long)load,
          (unsigned long long)remote);

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) { ilogf("[apc] snapshot failed"); return 0; }

    THREADENTRY32 te;
    te.dwSize = sizeof(te);
    int queued = 0, tried = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            /* Bosta duran is parcacigi thread'leri ve giris thread'i APC'yi
             * neredeyse aninda alir; hepsine sirayla kuyrukluyoruz. */
            long st = -1;
            if (rr_drv_queue_apc(te.th32ThreadID, load, remote, &st)) queued++;
            tried++;
            if (tried >= 128) break;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    ilogf("[apc] %d/%d thread'e APC kuyruklandi", queued, tried);
    if (!queued) return 0;

    /* Yukleyici asenkron calisir: modul listesini kisa araliklarla yokla. */
    for (int i = 0; i < 40; i++) {
        if (agent_loaded(loaded_name)) {
            ilogf("[apc] agent loaded via APC");
            return 1;
        }
        Sleep(100);
    }
    ilogf("[apc] module did not appear");
    return 0;
}

static int rr_drv_inject_dll_impl(uint32_t pid, const char* dll_path, char* error, size_t error_cap) {
    if (error && error_cap) error[0] = 0;
    if (!pid || !dll_path || !*dll_path || !rr_drv_ready()) {
        if (error && error_cap) snprintf(error, error_cap, "driver_unavailable");
        return 0;
    }
    rr_force_pid(pid);
    ilogf("begin inject pid=%lu path=%s", (unsigned long)pid, dll_path);

    /* Safety gate. Every observed kernel-exec attempt in this game ended with
     * the remote thread faulting at exit=C0000005, and an unhandled fault in a
     * thread terminates the whole process: the game was kicked a few seconds
     * after "begin inject" on every run. Creating a thread inside a protected
     * live process is what triggers it. Until a non-faulting loader exists,
     * refuse to start any remote thread unless the operator explicitly opts in
     * for diagnostics. This makes fast loot / FPS boost fail cleanly instead of
     * killing the match. */
    if (!env_flag("RR_ALLOW_REMOTE_THREAD")) {
        ilogf("agent injection disabled (safe mode): no remote thread created");
        if (error && error_cap)
            snprintf(error, error_cap, "injection_disabled_safe_mode");
        return 0;
    }
    if (inject_via_apc(pid, dll_path, module_name(dll_path))) {
        ilogf("agent loaded via APC");
        return 1;
    }
    /* Kernel exec (yeni thread + ayrilmis sayfa) hedef surecte C0000005 ile
     * sonuclaniyor; yalnizca acikca istenirse denenir. */
    if (!env_flag("RR_ALLOW_KEXEC")) {
        ilogf("APC path failed; kernel exec disabled (set RR_ALLOW_KEXEC=1 to try)");
        if (error && error_cap) snprintf(error, error_cap, "apc_failed");
        return 0;
    }
    if (inject_via_kernel_exec(pid, dll_path, module_name(dll_path))) {
        ilogf("agent loaded via kernel exec");
        return 1;
    }
    /* The IAT redirection patches the engine's own timing imports. That is the
     * fingerprint a protected game reacts to, and it is no longer used unless
     * the operator explicitly asks for it. */
    int allow_iat = g_iat_fallback || env_flag("RR_IAT_FALLBACK");
    if (!allow_iat) {
        ilogf("kernel exec failed; IAT fallback is disabled (default)");
        if (error && error_cap)
            snprintf(error, error_cap, "kernel_exec_failed_no_iat");
        return 0;
    }
    ilogf("kernel exec path failed; trying protected IAT fallback (opt-in)");
    uint64_t load = load_library_in(pid);
    if (!load) {
        if (error && error_cap) snprintf(error, error_cap, "LoadLibraryA address unavailable");
        return 0;
    }

    char full[MAX_PATH * 2];
    full[0] = 0;
    DWORD n = GetFullPathNameA(dll_path, (DWORD)sizeof(full), full, NULL);
    if (!n || n >= sizeof(full)) {
        if (error && error_cap) snprintf(error, error_cap, "invalid dll path");
        return 0;
    }
    size_t path_len = strlen(full) + 1;
    if (path_len > PATH_CAP) {
        if (error && error_cap) snprintf(error, error_cap, "dll path too long");
        return 0;
    }

    RR_HOOK hooks[MAX_HOOKS];
    int count = 0;
    uint64_t game_base = 0;
    uint32_t game_size = 0;
    /* GameAssembly.dll on this build is packed: its in-memory PE has no import
     * directory. UnityPlayer.dll and the system DLLs still expose normal IATs,
     * and UnityPlayer calls timing APIs every frame. Scan them all. */
    static const char* scan_modules[] = {
        "UnityPlayer.dll", "GameAssembly.dll", "kernel32.dll",
        "kernelbase.dll", "user32.dll", NULL
    };
    for (int mi = 0; scan_modules[mi] && count < MAX_HOOKS; ++mi) {
        uint64_t base = 0;
        uint32_t size = 0;
        const char* name = scan_modules[mi];
        if (!rr_module(name, &base, &size)) {
            ilogf("%s not found in target PEB", name);
            continue;
        }
        if (!strcmp(name, "GameAssembly.dll")) game_base = base;
        ilogf("%s base=%016llX size=%u", name, (unsigned long long)base, size);
        RR_HOOK more[MAX_HOOKS];
        int extra = find_iat_hooks(base, name, more, MAX_HOOKS - count);
        for (int i = 0; i < extra; ++i) hooks[count++] = more[i];
    }
    uint64_t image_base = rr_image_base();
    if (count < MAX_HOOKS && image_base && image_base != game_base) {
        RR_HOOK more[MAX_HOOKS];
        int extra = find_iat_hooks(image_base, "image", more, MAX_HOOKS - count);
        for (int i = 0; i < extra; ++i) hooks[count++] = more[i];
    }
    if (!count) {
        if (error && error_cap)
            snprintf(error, error_cap, "no hookable IAT entry for the agent loader");
        return 0;
    }

    uint8_t* image = (uint8_t*)calloc(IMAGE_SIZE, 1);
    if (!image) {
        if (error && error_cap) snprintf(error, error_cap, "out of memory");
        return 0;
    }
    uint64_t remote = 0;
    if (!rr_drv_alloc_remote(pid, IMAGE_SIZE, 0x40u /* PAGE_EXECUTE_READWRITE */, &remote)) {
        free(image);
        if (error && error_cap) snprintf(error, error_cap, "driver allocation failed");
        return 0;
    }

    image[FLAG_OFF] = 0;
    memcpy(image + PATH_OFF, full, path_len);
    for (int i = 0; i < count; ++i) {
        uint64_t code_va = remote + STUB_OFF + (uint64_t)i * STUB_STRIDE;
        build_iat_stub(image + STUB_OFF + (size_t)i * STUB_STRIDE, code_va,
                       remote + FLAG_OFF, remote + PATH_OFF, load, hooks[i].original);
    }

    if (!rr_write_pid(pid, remote, image, IMAGE_SIZE)) {
        free(image);
        if (error && error_cap) snprintf(error, error_cap, "stub write failed");
        return 0;
    }
    {
        uint8_t* verify = (uint8_t*)malloc(IMAGE_SIZE);
        int intact = verify && rr_read(remote, verify, IMAGE_SIZE) &&
                     memcmp(verify, image, IMAGE_SIZE) == 0;
        free(verify);
        if (!intact) {
            free(image);
            ilogf("[iat] remote stub verification failed at %016llX", (unsigned long long)remote);
            if (error && error_cap) snprintf(error, error_cap, "stub verification failed");
            return 0;
        }
    }

    uint8_t patched[MAX_HOOKS] = {0};
    int patched_count = 0;
    for (int i = 0; i < count; ++i) {
        uint64_t stub = remote + STUB_OFF + (uint64_t)i * STUB_STRIDE;
        uint32_t old_prot = 0;
        if (!user_addr(hooks[i].iat) || !user_addr(hooks[i].original)) continue;
        if (!rr_drv_protect_remote(pid, hooks[i].iat, 8, PAGE_READWRITE, &old_prot)) {
            ilogf("WARN IAT protect failed at %016llX", (unsigned long long)hooks[i].iat);
            continue;
        }
        int wrote = rr_write_pid(pid, hooks[i].iat, &stub, 8);
        uint32_t tmp_prot = 0;
        rr_drv_protect_remote(pid, hooks[i].iat, 8, old_prot, &tmp_prot);
        if (!wrote) {
            ilogf("WARN IAT patch failed at %016llX", (unsigned long long)hooks[i].iat);
        } else {
            patched[i] = 1;
            patched_count++;
            ilogf("patched %s -> stub %016llX", hooks[i].name, (unsigned long long)stub);
        }
    }
    if (!patched_count) {
        free(image);
        if (error && error_cap) snprintf(error, error_cap, "iat_protect_or_write_failed");
        return 0;
    }

    const char* loaded_name = module_name(dll_path);
    int ok = 0;
    for (int wait = 0; wait < 200; ++wait) {
        uint64_t base = 0;
        uint32_t size = 0;
        if (rr_module(loaded_name, &base, &size) && base) { ok = 1; break; }
        Sleep(100);
    }

    /* Restore only the import entries we actually patched. */
    for (int i = 0; i < count; ++i) {
        if (!patched[i]) continue;
        uint32_t old_prot = 0;
        if (rr_drv_protect_remote(pid, hooks[i].iat, 8, PAGE_READWRITE, &old_prot)) {
            if (!rr_write_pid(pid, hooks[i].iat, &hooks[i].original, 8))
                ilogf("WARN IAT restore failed at %016llX", (unsigned long long)hooks[i].iat);
            uint32_t tmp_prot = 0;
            rr_drv_protect_remote(pid, hooks[i].iat, 8, old_prot, &tmp_prot);
        } else {
            ilogf("WARN IAT restore protect failed at %016llX", (unsigned long long)hooks[i].iat);
        }
    }
    free(image);

    if (ok) {
        ilogf("agent loaded");
        return 1;
    }
    if (error && error_cap)
        snprintf(error, error_cap, "agent did not load after %d IAT hooks", patched_count);
    ilogf("FAILED after %d IAT hooks", patched_count);
    return 0;
}

int rr_drv_inject_dll(uint32_t pid, const char* dll_path, char* error, size_t error_cap) {
    int ok = 0;
    __try {
        ok = rr_drv_inject_dll_impl(pid, dll_path, error, error_cap);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        unsigned long code = (unsigned long)GetExceptionCode();
        ilogf("[seh] exception 0x%08lX caught during inject (pid=%lu)", code, (unsigned long)pid);
        if (error && error_cap)
            snprintf(error, error_cap, "inject_exception_0x%08lX", code);
        ok = 0;
    }
    return ok;
}
