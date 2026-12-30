/*
 * ps3recomp game project -- game-specific hooks and overrides.
 *
 * main.cpp is the runner and is game-agnostic. This file is where a port puts
 * everything that is not: the PRX loading hook it must answer, overrides for
 * firmware functions the HLE library gets wrong for this title, and patches
 * over recompiled code.
 *
 * It starts out as the empty version of all of that, which is what a game with
 * no lifted PRX and no overrides needs.
 */

#include <cstdio>
#include <cstring>

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

/* ---------------------------------------------------------------------------
 * PRX loading
 *
 * main.cpp calls this once, after the lifted function table is registered and
 * vm_base is live, before the game runs. A title that lifts a real system PRX
 * -- libsre, which is cellSpurs and cellSync -- loads its image into guest RAM
 * here and registers its exports. Most ports never need to: the HLE library
 * answers those modules instead.
 * -----------------------------------------------------------------------*/

extern "C" void ps3_hle_register(unsigned int nid, const char* name, void* handler);
extern "C" void cellSpursInitializeWithAttribute(void);

/* BoZ: real cellGcmGetTileInfo() takes no argument and returns a GUEST pointer to
 * the 15-entry CellGcmTileInfo register array {tile, limit, pitch, format} (BE).
 * The runtime's version takes an index and returns a host pointer, so the Axl
 * engine asserted (axl_gfx_ps3_internal_tile.cpp:148 raw_tile_info). Rebuild the
 * array from the runtime's tile state, packed like RSX GcmTileInfo::pack(). */
#include "ppu_context.h"
#include "../../libs/video/cellGcmSys.h"
extern "C" uint8_t* vm_base;
extern "C" void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
extern "C" CellGcmTileInfo* cellGcmGetTileInfo(u8 index);
static const uint32_t BOZ_TILE_EA = 0x0FFFF000u;   /* free gap above the main stack top */
static void be32(uint32_t ea, uint32_t v)
{
    uint8_t* p = vm_base + ea;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void boz_gcm_get_tile_info(ppu_context* ctx)
{
    for (u8 i = 0; i < 15; i++) {
        CellGcmTileInfo* t = cellGcmGetTileInfo(i);
        uint32_t tile = 0, limit = 0, pitch = 0, format = 0;
        if (t && t->size) {
            uint32_t loc = t->tile & 0xFF;
            tile   = (loc + 1) | (t->bank << 4) | ((t->offset / 0x10000) << 16) | (loc << 31);
            limit  = (((t->offset + t->size - 1) / 0x10000) << 16) | (loc << 31);
            pitch  = (t->pitch / 0x100) << 8;
            format = t->base | ((t->base + ((t->size - 1) / 0x10000)) << 13) | (t->format << 26) | (1u << 30);
        }
        uint32_t ea = BOZ_TILE_EA + i * 16;
        be32(ea, tile); be32(ea + 4, limit); be32(ea + 8, pitch); be32(ea + 12, format);
    }
    ctx->gpr[3] = BOZ_TILE_EA;
}

extern "C" void ps3_load_prx_modules(void)
{
    ps3_hle_register_ctx(0x657571F7u, "cellGcmGetTileInfo(BoZ guest array)", boz_gcm_get_tile_info);
    /* BoZ: cellSpursInitializeWithAttribute2 has the v1 signature (spurs, attr);
     * the runtime only implements v1, so route the v2 NID to it. */
    ps3_hle_register(0x30AA96C4u, "cellSpursInitializeWithAttribute2(->v1)",
                     (void*)cellSpursInitializeWithAttribute);
}

/* ---------------------------------------------------------------------------
 * Example: Override a specific NID
 *
 * The module system resolves function imports by NID.  To replace a default
 * HLE stub with custom logic, register your function at init time.
 * -----------------------------------------------------------------------*/

/*
 * Example: override cellGcmSetFlipMode (NID 0xA53D12AE) to force vsync.
 *
 *   static void my_cellGcmSetFlipMode(u32 mode)
 *   {
 *       printf("[hook] cellGcmSetFlipMode: forcing VSYNC (was %u)\n", mode);
 *       // Force vsync regardless of what the game requested
 *       cellGcmSetFlipMode(CELL_GCM_DISPLAY_VSYNC);
 *   }
 *
 * Then in your init code:
 *
 *   ps3::modules::override_nid(0xA53D12AE,
 *       reinterpret_cast<void*>(my_cellGcmSetFlipMode));
 */

/* ---------------------------------------------------------------------------
 * Example: Hook into module loading
 *
 * You can intercept cellSysmoduleLoadModule to perform custom actions
 * when a particular module is loaded.
 * -----------------------------------------------------------------------*/

/*
 *   static s32 my_loadmodule_hook(u16 id)
 *   {
 *       printf("[hook] Module 0x%04X loaded\n", id);
 *
 *       if (id == CELL_SYSMODULE_AUDIO) {
 *           // Perform custom audio backend initialization
 *           init_my_audio_backend();
 *       }
 *
 *       // Call the original implementation
 *       return cellSysmoduleLoadModule(id);
 *   }
 */

/* ---------------------------------------------------------------------------
 * Game-specific patches
 *
 * Sometimes you need to patch recompiled code at specific addresses.
 * Use the patch system to modify behavior without editing generated code.
 * -----------------------------------------------------------------------*/

/*
 *   // Skip an integrity check at guest address 0x00812FA0
 *   ps3::patches::nop_range(0x00812FA0, 0x00812FB0);
 *
 *   // Replace a function call with a direct return
 *   ps3::patches::force_return(0x009A1000, 0);  // return 0
 */
