#ifndef HK_CHARGE_GUARD_H
#define HK_CHARGE_GUARD_H

// HaruKaze v0.8.5 — nanosecond-scale factory charge animation guard.
// Patches the in-memory GOT slots of libmcucommodule.so for the two exported
// MCUCOM signal emitters, dynamically resolved by symbol name (no hardcoded
// offsets). Fails open if anything is missing; never touches NAND or sysfs.

#include <dlfcn.h>
#include <link.h>
#include <elf.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

namespace hk_guard {

static const char *kSymElectricityConnect =
    "_ZN12MCUCOMModule38MCUCOM_SIGNAL_LAMP_ELECTRICITY_CONNECTEi";
static const char *kSymLampCharging =
    "_ZN12MCUCOMModule27MCUCOM_SIGNAL_LAMP_CHARGINGEi";

typedef void (*EmitFn)(void *self, int val);

static EmitFn g_orig_elec = nullptr;
static EmitFn g_orig_chg = nullptr;

static volatile uint8_t  g_guard_enabled = 1;
static volatile uint8_t  g_suppress_charge = 0;
static volatile uint32_t g_suppressed_hits = 0;
static volatile int      g_last_raw_elec = 0;
static volatile int      g_last_raw_chg = 0;
static volatile uint8_t  g_ui_showing_charge = 0;
static volatile uint8_t  g_lamp_charge_hint = 0;
static volatile uint8_t  g_installed = 0;
static volatile uint8_t  g_kick_done = 0;
static volatile uint8_t  g_replay_done = 0;
static uint32_t g_install_attempts = 0;
static bool g_fail_logged = false;

static void hookElectricityConnect(void *self, int val)
{
    g_last_raw_elec = val;
    if (g_guard_enabled && g_suppress_charge && val != 0) {
        __sync_fetch_and_add(&g_suppressed_hits, 1u);
        return;
    }
    g_ui_showing_charge = (val == 1) ? 1 : 0;
    if (g_orig_elec) g_orig_elec(self, val);
}

static void hookLampCharging(void *self, int val)
{
    g_last_raw_chg = val;
    if (g_guard_enabled && g_suppress_charge && val != 0) {
        __sync_fetch_and_add(&g_suppressed_hits, 1u);
        return;
    }
    if (g_orig_chg) g_orig_chg(self, val);
}

static inline void setEnabled(bool on)
{
    g_guard_enabled = on ? 1u : 0u;
    if (!on) {
        g_kick_done = 0;
        g_replay_done = 0;
    }
}

static inline void observeLampByte(uint8_t lampB8)
{
    g_lamp_charge_hint = (lampB8 & 0x50u) ? 1u : 0u;
}

static inline uint32_t suppressedHits()
{
    return __sync_add_and_fetch(&g_suppressed_hits, 0u);
}

static inline bool isInstalled()
{
    return g_installed != 0;
}

static inline bool isShowingCharge()
{
    return g_ui_showing_charge != 0;
}

static inline void onTick(void *self, bool suppressCharge)
{
    g_suppress_charge = suppressCharge ? 1u : 0u;
    if (!g_guard_enabled || !g_orig_elec || !g_orig_chg) {
        g_kick_done = 0;
        g_replay_done = 0;
        return;
    }
    if (suppressCharge) {
        g_replay_done = 0;
        // Kick the factory ChargeWidget back to the main cluster once when
        // entering riding suppression. The original emitters run on the
        // Launcher main thread so Qt slots execute synchronously and safely.
        if (!g_kick_done && (g_ui_showing_charge != 0 || g_lamp_charge_hint != 0)) {
            if (g_orig_chg) g_orig_chg(self, 0);
            if (g_orig_elec) g_orig_elec(self, 0);
            g_ui_showing_charge = 0;
            g_kick_done = 1;
        }
    } else {
        g_kick_done = 0;
        // After the 2 s parked cooldown, replay a real parked charge session.
        if (g_ui_showing_charge == 0 && g_last_raw_elec == 1) {
            if (!g_replay_done) {
                if (g_orig_elec) g_orig_elec(self, 1);
                if (g_orig_chg) g_orig_chg(self, g_last_raw_chg);
                g_ui_showing_charge = 1;
                g_replay_done = 1;
            }
        } else if (g_last_raw_elec != 1) {
            g_replay_done = 0;
        }
    }
}

#if defined(__arm__)
struct PatchCtx {
    uintptr_t base;
    uintptr_t got_slots[8];
    int       prots[8];
    uint8_t   kinds[8]; /* 0 = electricity_connect, 1 = lamp_charging */
    uint32_t  sym_elec;
    uint32_t  sym_chg;
    int       nslots;
};

static int prot_for_va(const struct dl_phdr_info *info, uintptr_t va)
{
    const uintptr_t base = info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr) &ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD) continue;
        const uintptr_t lo = base + ph.p_vaddr;
        const uintptr_t hi = lo + ph.p_memsz;
        if (va >= lo && va < hi) {
            int prot = 0;
            if (ph.p_flags & PF_R) prot |= PROT_READ;
            if (ph.p_flags & PF_W) prot |= PROT_WRITE;
            if (ph.p_flags & PF_X) prot |= PROT_EXEC;
            return prot;
        }
    }
    return PROT_READ | PROT_WRITE;
}

static void scan_rel_table(uintptr_t base, const Elf32_Rel *rel, uintptr_t relsz,
                           const Elf32_Sym *symtab, const char *strtab, PatchCtx *ctx)
{
    if (!rel || !symtab || !strtab || relsz < sizeof(Elf32_Rel)) return;
    const size_t count = relsz / sizeof(Elf32_Rel);
    for (size_t i = 0; i < count && ctx->nslots < 8; ++i) {
        const uint32_t type = ELF32_R_TYPE(rel[i].r_info);
        if (type != R_ARM_GLOB_DAT && type != R_ARM_JUMP_SLOT) continue;
        const uint32_t symidx = ELF32_R_SYM(rel[i].r_info);
        const Elf32_Sym &sym = symtab[symidx];
        const char *name = strtab + sym.st_name;
        if (strcmp(name, kSymElectricityConnect) == 0) {
            if (ctx->sym_elec == 0u) ctx->sym_elec = sym.st_value;
            ctx->got_slots[ctx->nslots] = base + rel[i].r_offset;
            ctx->prots[ctx->nslots] = -1;
            ctx->kinds[ctx->nslots] = 0;
            ++ctx->nslots;
        } else if (strcmp(name, kSymLampCharging) == 0) {
            if (ctx->sym_chg == 0u) ctx->sym_chg = sym.st_value;
            ctx->got_slots[ctx->nslots] = base + rel[i].r_offset;
            ctx->prots[ctx->nslots] = -1;
            ctx->kinds[ctx->nslots] = 1;
            ++ctx->nslots;
        }
    }
}

static int findLibAndSlots(struct dl_phdr_info *info, size_t, void *data)
{
    PatchCtx *ctx = static_cast<PatchCtx *>(data);
    if (!info->dlpi_name || !strstr(info->dlpi_name, "libmcucommodule.so")) return 0;
    const uintptr_t base = info->dlpi_addr;
    const ElfW(Dyn) *dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr) &ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const ElfW(Dyn) *>(base + ph.p_vaddr);
            break;
        }
    }
    if (!dyn) return 0;
    uintptr_t symtab = 0, strtab = 0, rel = 0, relsz = 0, jmprel = 0, pltrelsz = 0;
    for (uint32_t i = 0; dyn[i].d_tag != DT_NULL; ++i) {
        const uintptr_t v = static_cast<uintptr_t>(dyn[i].d_un.d_ptr);
        const uintptr_t fixed = (base && v < base) ? (v + base) : v;
        switch (dyn[i].d_tag) {
            case DT_SYMTAB:   symtab = fixed; break;
            case DT_STRTAB:   strtab = fixed; break;
            case DT_REL:      rel = fixed; break;
            case DT_RELSZ:    relsz = static_cast<uintptr_t>(dyn[i].d_un.d_val); break;
            case DT_JMPREL:   jmprel = fixed; break;
            case DT_PLTRELSZ: pltrelsz = static_cast<uintptr_t>(dyn[i].d_un.d_val); break;
            default: break;
        }
    }
    if (!symtab || !strtab) return 0;
    ctx->base = base;
    scan_rel_table(base, reinterpret_cast<const Elf32_Rel *>(rel), relsz,
                   reinterpret_cast<const Elf32_Sym *>(symtab),
                   reinterpret_cast<const char *>(strtab), ctx);
    scan_rel_table(base, reinterpret_cast<const Elf32_Rel *>(jmprel), pltrelsz,
                   reinterpret_cast<const Elf32_Sym *>(symtab),
                   reinterpret_cast<const char *>(strtab), ctx);
    // Record original protections for every collected slot.
    for (int i = 0; i < ctx->nslots; ++i) {
        ctx->prots[i] = prot_for_va(info, ctx->got_slots[i]);
    }
    return 1;
}
#endif

static inline void logGuard(const char *msg, unsigned long a, unsigned long b)
{
    fprintf(stderr, "[HK-GUARD] %s (0x%lx, 0x%lx)\n", msg, a, b);
    fflush(stderr);
}

static inline bool ensureInstalled()
{
    if (g_installed) return true;
    if (++g_install_attempts > 20u) return false;
#if !defined(__arm__)
    if (!g_fail_logged) {
        g_fail_logged = true;
        logGuard("hook unavailable on non-ARM build", 0, 0);
    }
    return false;
#else
    const char *paths[] = {
        "/application/lib/module/default/libmcucommodule.so",
        "/application/lib/module/libmcucommodule.so",
        "libmcucommodule.so"
    };
    void *handle = nullptr;
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        handle = ::dlopen(paths[i], RTLD_LAZY | RTLD_NOLOAD);
        if (handle) break;
    }
    if (handle) {
        g_orig_elec = reinterpret_cast<EmitFn>(::dlsym(handle, kSymElectricityConnect));
        g_orig_chg = reinterpret_cast<EmitFn>(::dlsym(handle, kSymLampCharging));
    }
    PatchCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ::dl_iterate_phdr(&findLibAndSlots, &ctx);
    if (!g_orig_elec && ctx.sym_elec) {
        g_orig_elec = reinterpret_cast<EmitFn>(reinterpret_cast<uintptr_t>(ctx.base + ctx.sym_elec));
    }
    if (!g_orig_chg && ctx.sym_chg) {
        g_orig_chg = reinterpret_cast<EmitFn>(reinterpret_cast<uintptr_t>(ctx.base + ctx.sym_chg));
    }
    if (!g_orig_elec || !g_orig_chg || ctx.nslots == 0) {
        if (!g_fail_logged) {
            g_fail_logged = true;
            logGuard("fail-open: libmcucommodule symbols not found slots=", (unsigned long)ctx.nslots, 0);
        }
        return false;
    }

    const long pageSz = ::sysconf(_SC_PAGESIZE);
    const size_t page = pageSz > 0 ? static_cast<size_t>(pageSz) : 4096u;
    uintptr_t elecSlot = 0, chgSlot = 0;
    for (int i = 0; i < ctx.nslots; ++i) {
        const uintptr_t addr = ctx.got_slots[i];
        const uintptr_t pageAddr = addr & ~(static_cast<uintptr_t>(page) - 1u);
        const int prot = ctx.prots[i] >= 0 ? ctx.prots[i] : (PROT_READ | PROT_WRITE);
        if (::mprotect(reinterpret_cast<void *>(pageAddr), page, prot | PROT_READ | PROT_WRITE) != 0) {
            continue;
        }
        if (ctx.kinds[i] == 0) {
            *reinterpret_cast<volatile uintptr_t *>(addr) =
                reinterpret_cast<uintptr_t>(&hookElectricityConnect);
            elecSlot = addr;
        } else {
            *reinterpret_cast<volatile uintptr_t *>(addr) =
                reinterpret_cast<uintptr_t>(&hookLampCharging);
            chgSlot = addr;
        }
        ::mprotect(reinterpret_cast<void *>(pageAddr), page, prot);
    }
    if (elecSlot && chgSlot) {
        g_installed = 1;
        g_fail_logged = false;
        logGuard("hooked ELECTRICITY_CONNECT + CHARGING GOT slots", elecSlot, chgSlot);
        return true;
    }
    if (!g_fail_logged) {
        g_fail_logged = true;
        logGuard("fail-open: GOT patch incomplete elec/chg", elecSlot, chgSlot);
    }
    return false;
#endif
}

} // namespace hk_guard

#endif /* HK_CHARGE_GUARD_H */
