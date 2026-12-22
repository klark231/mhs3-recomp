#!/usr/bin/env python3
"""After the eden-*.patch files: quad swaps for a fragment shader's butterflies by 1..3 where the device's subgroups are
off (from MH Rise's port, where Eden is kept in the repo with this change).

A butterfly by 1, 2 or 3 in a fragment shader stays inside the 2x2 quad: games use it for their own derivatives. A quad
is 4 invocations whatever the subgroup size, so it still works where the other subgroup operations are off (subgroups
smaller than the Switch's warp of 32: Mali's 16, program.cpp). Without this, Eden's fallback there returns each pixel's
own value and every slope the game works out by hand comes out zero.

A script instead of a patch: it goes in right after the function's signature, whatever the patches before changed in its
body. Run once (it checks for its own mark).
"""
import re
import sys

path = sys.argv[1]
src = open(path, encoding="utf-8").read()
MARK = "quad swaps without subgroups (eden_quad_butterfly.py)"
if MARK in src:
    sys.exit(0)
sig = re.search(r"Id EmitShuffleButterfly\(EmitContext& ctx, IR::Inst\* inst, Id value, Id index, Id clamp,\s*"
                r"Id segmentation_mask\) \{\n", src)
if not sig:
    sys.exit("eden_quad_butterfly.py: EmitShuffleButterfly not found in " + path)
block = """    // %s: a butterfly by 1..3 in a fragment shader is a swap inside
    // its 2x2 quad, which holds on subgroups of any size; there every quad lane counts as in range.
    {
        const IR::Value lane{inst->Arg(1)};
        if (ctx.stage == Stage::Fragment && ctx.profile.support_quad_shuffles && !StageSupportsSubgroups(ctx) &&
            lane.IsImmediate() && lane.U32() >= 1 && lane.U32() <= 3) {
            ctx.AddCapability(spv::Capability::GroupNonUniformQuad);
            const Id swapped{ctx.OpGroupNonUniformQuadBroadcast(ctx.U32[1], SubgroupScope(ctx), value,
                                                                ctx.Const(lane.U32() - 1))};
            ctx.opcode_rewrites.emplace_back(swapped.value, spv::Op::OpGroupNonUniformQuadSwap);
            SetInBoundsFlag(inst, ctx.true_value);
            return swapped;
        }
    }
""" % MARK
src = src[:sig.end()] + block + src[sig.end():]
open(path, "w", encoding="utf-8").write(src)
print("eden: quad swaps for butterflies without subgroups")
