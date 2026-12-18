#!/bin/bash
# Writes a tiny synthetic builder/gen (no game code), in the code generator's format, so CI can
# test the module toolchain of a package.
#   base/tools/make_test_gen.sh <package dir>
set -e
G="$1/builder/gen"; mkdir -p "$G"
cat > "$G/aot_gen_00.cpp" <<'X'
#include "vnba/gen/vnba_gen_prelude.h"
void b_0C020500_000001_00000000(Sh4Context *ctx)
{
	ctx->pc = ctx->jdyn;
}
X
cat > "$G/aot_gen_table.cpp" <<'X'
#include "hw/sh4/aot/aot_runtime.h"
void b_0C020500_000001_00000000(Sh4Context *);
const AotBlockEntry aot_blocks[] = {
	{ 0x0C020500u, 0x000001u, 0x00000000u, 4u, b_0C020500_000001_00000000 },
};
const size_t aot_block_count = sizeof(aot_blocks) / sizeof(aot_blocks[0]);
u32 vnba_link[1];
extern const unsigned vnba_gen_version = 0;
X
