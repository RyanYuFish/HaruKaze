#ifndef HK_CAN_BRIDGE_H
#define HK_CAN_BRIDGE_H

/* HaruKaze v0.9.4 — AE7-only CFCP <-> CAN1 (0x721/0x7A1) runtime relay.
 *
 * Uplink (GD32 -> Linux -> HatsuKaze):
 *   Dynamically hooks libmcucommodule.so's GOT entry for
 *   MCUCOMModule::mcucom_rx_setitem6(std::vector<uint8_t>) (same pattern as
 *   hk_charge_guard.h). Intercepts ONLY 12-byte frames starting with 0xA5 0x5A
 *   carrying [0xA5, 0x5A, seq, dlc, d0..d7] from GD32 v2.2's 0x21709304 hook,
 *   deduplicates by seq, pushes into /tmp/hk-can-bridge.shm, and returns early
 *   without disturbing stock 8-byte setitem6 traffic.
 *
 * Downlink (HatsuKaze -> Linux -> GD32):
 *   Polled on a lightweight 10 ms QTimer inside Launcher (only on AE7). When
 *   tx_head != tx_tail, pops at most 1 frame per 10 ms tick (never overrunning
 *   GD32 v2.2's 5 ms TX mailbox) and sends 12 bytes [0xA5, 0x5A, 0x21, 0x07,
 *   d0..d7] via CfcpControl::setBytesVehiclePropValue(0x21709700, 0, vec).
 *
 * Zero-impact on AE5i: never initialized or hooked when !isAe7_.
 */

#include "hk_can_bridge_shm.h"
#include "hk_bridge_shm.h"

#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hk_can {

static const char *kSymRxSetitem6 =
    "_ZN12MCUCOMModule18mcucom_rx_setitem6ESt6vectorIhSaIhEE";
static const char *kSymCfcpGetInstance =
    "_ZN11CfcpControl11getInstanceEv";
static const char *kSymCfcpSetBytes =
    "_ZN11CfcpControl24setBytesVehiclePropValueEiiSt6vectorIhSaIhEE";

/* ARM EABI GCC libstdc++ std::vector<uint8_t> layout (3 pointers, passed by
 * hidden pointer in r1 / r3; caller owns and destroys the temporary). */
struct RawByteVec {
    uint8_t *begin;
    uint8_t *end;
    uint8_t *cap;
};

typedef void  (*FnRxSetitem6Raw)(void *self, const RawByteVec *vec);
typedef void *(*FnCfcpInst)();
typedef int   (*FnCfcpSetBytesRaw)(void *self, int propId, int areaId, const RawByteVec *vec);

static HkCanBridgeShm   *g_shm = nullptr;
static FnRxSetitem6Raw   g_orig_rx_setitem6 = nullptr;
static FnCfcpInst        g_cfcp_inst = nullptr;
static FnCfcpSetBytesRaw g_cfcp_set_bytes = nullptr;
static volatile uint8_t  g_rx_hooked = 0;
static volatile uint8_t  g_initialized = 0;
static uint32_t          g_hook_attempts = 0;
static bool              g_fail_logged = false;

static void hookRxSetitem6(void *self, const RawByteVec *vec)
{
    if (vec && vec->begin && vec->end >= vec->begin) {
        const size_t len = static_cast<size_t>(vec->end - vec->begin);
        if (len == 12u && vec->begin[0] == 0xA5u && vec->begin[1] == 0x5Au) {
            if (g_shm) {
                hk_can_bridge_push_rx(g_shm, vec->begin[2], vec->begin[3],
                                      vec->begin + 4, hk_monotonic_ms());
            }
            return;
        }
    }
    if (g_orig_rx_setitem6) {
        g_orig_rx_setitem6(self, vec);
    }
}

#if defined(__arm__)
struct CanPatchCtx {
    uintptr_t base;
    uintptr_t got_slots[4];
    int       prots[4];
    uint32_t  sym_val;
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

static void scan_rel(uintptr_t base, const Elf32_Rel *rel, uintptr_t relsz,
                     const Elf32_Sym *symtab, const char *strtab, CanPatchCtx *ctx)
{
    if (!rel || !symtab || !strtab || relsz < sizeof(Elf32_Rel)) return;
    const size_t count = relsz / sizeof(Elf32_Rel);
    for (size_t i = 0; i < count && ctx->nslots < 4; ++i) {
        const uint32_t type = ELF32_R_TYPE(rel[i].r_info);
        if (type != R_ARM_GLOB_DAT && type != R_ARM_JUMP_SLOT) continue;
        const uint32_t symidx = ELF32_R_SYM(rel[i].r_info);
        const Elf32_Sym &sym = symtab[symidx];
        const char *name = strtab + sym.st_name;
        if (strcmp(name, kSymRxSetitem6) == 0) {
            if (ctx->sym_val == 0u) ctx->sym_val = sym.st_value;
            ctx->got_slots[ctx->nslots] = base + rel[i].r_offset;
            ctx->prots[ctx->nslots] = -1;
            ++ctx->nslots;
        }
    }
}

static int findSetitem6Slot(struct dl_phdr_info *info, size_t, void *data)
{
    CanPatchCtx *ctx = static_cast<CanPatchCtx *>(data);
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
    scan_rel(base, reinterpret_cast<const Elf32_Rel *>(rel), relsz,
             reinterpret_cast<const Elf32_Sym *>(symtab),
             reinterpret_cast<const char *>(strtab), ctx);
    scan_rel(base, reinterpret_cast<const Elf32_Rel *>(jmprel), pltrelsz,
             reinterpret_cast<const Elf32_Sym *>(symtab),
             reinterpret_cast<const char *>(strtab), ctx);
    for (int i = 0; i < ctx->nslots; ++i) {
        ctx->prots[i] = prot_for_va(info, ctx->got_slots[i]);
    }
    return 1;
}
#endif

static inline void updateFlags()
{
    if (!g_shm) return;
    uint32_t fl = HK_CBF_AE7;
    if (g_rx_hooked) fl |= HK_CBF_HOOK_RX_OK;
    if (g_cfcp_inst && g_cfcp_set_bytes) fl |= HK_CBF_CFCP_TX_OK;
    if ((fl & (HK_CBF_HOOK_RX_OK | HK_CBF_CFCP_TX_OK)) ==
        (HK_CBF_HOOK_RX_OK | HK_CBF_CFCP_TX_OK)) {
        fl |= HK_CBF_READY;
    }
    g_shm->flags = fl;
    __sync_synchronize();
}

static inline void resolveCfcp(void *dlHandle)
{
    if (!g_cfcp_inst) {
        if (dlHandle && dlHandle != RTLD_DEFAULT) {
            g_cfcp_inst = reinterpret_cast<FnCfcpInst>(::dlsym(dlHandle, kSymCfcpGetInstance));
        }
        if (!g_cfcp_inst) {
            g_cfcp_inst = reinterpret_cast<FnCfcpInst>(::dlsym(RTLD_DEFAULT, kSymCfcpGetInstance));
        }
    }
    if (!g_cfcp_set_bytes) {
        if (dlHandle && dlHandle != RTLD_DEFAULT) {
            g_cfcp_set_bytes = reinterpret_cast<FnCfcpSetBytesRaw>(::dlsym(dlHandle, kSymCfcpSetBytes));
        }
        if (!g_cfcp_set_bytes) {
            g_cfcp_set_bytes = reinterpret_cast<FnCfcpSetBytesRaw>(::dlsym(RTLD_DEFAULT, kSymCfcpSetBytes));
        }
    }
}

static inline bool ensureInitialized(void *dlHandle)
{
    if (!g_shm) {
        const int fd = ::open(HK_CAN_BRIDGE_SHM_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) {
            if (::ftruncate(fd, sizeof(HkCanBridgeShm)) == 0) {
                void *m = ::mmap(nullptr, sizeof(HkCanBridgeShm),
                                 PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (m != MAP_FAILED) {
                    g_shm = static_cast<HkCanBridgeShm *>(m);
                    hk_can_bridge_init_struct(g_shm);
                }
            }
            ::close(fd);
        }
    }
    resolveCfcp(dlHandle);
    if (!g_rx_hooked && g_hook_attempts < 20u) {
        ++g_hook_attempts;
#if defined(__arm__)
        if (dlHandle && dlHandle != RTLD_DEFAULT && !g_orig_rx_setitem6) {
            g_orig_rx_setitem6 = reinterpret_cast<FnRxSetitem6Raw>(
                ::dlsym(dlHandle, kSymRxSetitem6));
        }
        CanPatchCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ::dl_iterate_phdr(&findSetitem6Slot, &ctx);
        if (!g_orig_rx_setitem6 && ctx.sym_val) {
            g_orig_rx_setitem6 = reinterpret_cast<FnRxSetitem6Raw>(
                static_cast<uintptr_t>(ctx.base + ctx.sym_val));
        }
        if (g_orig_rx_setitem6 && ctx.nslots > 0) {
            const long pageSz = ::sysconf(_SC_PAGESIZE);
            const size_t page = pageSz > 0 ? static_cast<size_t>(pageSz) : 4096u;
            uintptr_t patched = 0;
            for (int i = 0; i < ctx.nslots; ++i) {
                const uintptr_t addr = ctx.got_slots[i];
                const uintptr_t pageAddr = addr & ~(static_cast<uintptr_t>(page) - 1u);
                const int prot = ctx.prots[i] >= 0 ? ctx.prots[i] : (PROT_READ | PROT_WRITE);
                if (::mprotect(reinterpret_cast<void *>(pageAddr), page,
                               prot | PROT_READ | PROT_WRITE) != 0) {
                    continue;
                }
                *reinterpret_cast<volatile uintptr_t *>(addr) =
                    reinterpret_cast<uintptr_t>(&hookRxSetitem6);
                ::mprotect(reinterpret_cast<void *>(pageAddr), page, prot);
                patched = addr;
            }
            if (patched) {
                g_rx_hooked = 1;
                g_fail_logged = false;
                fprintf(stderr, "[HK-CAN] hooked mcucom_rx_setitem6 GOT 0x%lx\n",
                        static_cast<unsigned long>(patched));
                fflush(stderr);
            }
        } else if (!g_fail_logged && g_hook_attempts >= 5u) {
            g_fail_logged = true;
            fprintf(stderr, "[HK-CAN] fail-open: setitem6 GOT unavailable slots=%d\n",
                    ctx.nslots);
            fflush(stderr);
        }
#endif
    }
    g_initialized = 1;
    updateFlags();
    return g_shm != nullptr && g_rx_hooked != 0 && g_cfcp_inst != nullptr && g_cfcp_set_bytes != nullptr;
}

/* Called every 10 ms on Launcher main thread (AE7 only).
 * Idle cost: single volatile compare (~2 ns).
 * Active cost: pops at most 1 TX frame per 10 ms tick to stay cleanly within
 * GD32 v2.2's 5 ms single-slot CAN0 TX mailbox cadence.
 */
static inline void pollTxFast()
{
    if (!g_shm) return;
    if (g_shm->tx_head == g_shm->tx_tail) return;
    if (!g_cfcp_inst || !g_cfcp_set_bytes) {
        g_shm->tx_err = g_shm->tx_err + 1u;
        return;
    }
    HkCanFrame f;
    if (!hk_can_bridge_pop_tx(g_shm, &f)) return;
    if (f.can_id != HK_CAN_BRIDGE_TX_ID || f.dlc == 0u || f.dlc > 8u) {
        g_shm->tx_err = g_shm->tx_err + 1u;
        return;
    }
    void *inst = g_cfcp_inst();
    if (!inst) {
        g_shm->tx_err = g_shm->tx_err + 1u;
        return;
    }
    uint8_t wire[12];
    wire[0] = 0xA5u;
    wire[1] = 0x5Au;
    wire[2] = 0x21u; /* 0x0721 LE */
    wire[3] = 0x07u;
    memcpy(wire + 4, f.data, 8u);
    RawByteVec vec = { wire, wire + 12, wire + 12 };
    (void)g_cfcp_set_bytes(inst, 0x21709700, 0, &vec);
    g_shm->tx_sent = g_shm->tx_sent + 1u;
}

static inline void shutdown()
{
    if (g_shm) {
        g_shm->flags = 0u;
        ::munmap(g_shm, sizeof(HkCanBridgeShm));
        g_shm = nullptr;
    }
    g_initialized = 0;
}

} // namespace hk_can

#endif /* HK_CAN_BRIDGE_H */
