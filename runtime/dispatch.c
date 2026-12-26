#include "recomp_runtime.h"
#include "wwp_images.h"
#include "wwp_runtime.h"

void wwp_exe_dispatch(CpuContext* ctx, uint32_t va);
void lg_landgen_dispatch(CpuContext* ctx, uint32_t va);

void recomp_dispatch_external(CpuContext* ctx, uint32_t va) {
    if (ctx->module_id == 1u) {
        recomp_unimplemented(ctx, va, "unresolved indirect call target in Landgen.exe");
        return;
    }
    if (!wwp_dispatch_external((WWPProcess*)ctx, va)) {
        recomp_unimplemented(ctx, va, "unresolved indirect call target");
    }
}

void recomp_dispatch(CpuContext* ctx, uint32_t va) {
    if (ctx->module_id == 1u) {
        if (va - WWP_LANDGEN_IMAGE_BASE < WWP_LANDGEN_IMAGE_SIZE) {
            lg_landgen_dispatch(ctx, va);
        } else {
            recomp_dispatch_external(ctx, va);
        }
        return;
    }
    if (va - WWP_EXE_IMAGE_BASE < WWP_EXE_IMAGE_SIZE) {
        wwp_exe_dispatch(ctx, va);
    } else {
        recomp_dispatch_external(ctx, va);
    }
}
