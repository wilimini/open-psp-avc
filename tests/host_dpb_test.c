/*
 * host_dpb_test.c - Host-side unit tests for open-psp-avc DPB, POC, RefList,
 * EDRAM pool geometry, and Stream DMA address encoding.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "open_avc.h"
#include "avc_asic.h"
#include "avc_internal.h"

/* Stubs for ASIC functions referenced by avc_edram.c */
static void test_dma_addr(void)
{
    /* Verify avc_encode_stream_dma_addr against known Sony values */
    uint32_t e0 = avc_encode_stream_dma_addr(0x00000000u);
    assert(e0 == 0x00000000u);
    uint32_t e1 = avc_encode_stream_dma_addr(0x08800000u);
    assert((e1 & 0x40000u) != 0u); /* Main RAM bit set */
    uint32_t e2 = avc_encode_stream_dma_addr(0x003ffff0u);
    assert((e2 & 0x40000u) == 0u); /* EDRAM bit clear */
    printf("[PASS] test_dma_addr\n");
}

static void test_edram_geometry(void)
{
    OpenAvcCtx ctx;
    memset(&ctx, 0, sizeof(ctx));

    /* 480x272, 3 refs, Slim Mode 5 */
    assert(avc_edram_configure(&ctx, 480, 272, 3, OPEN_AVC_EDRAM_MODE5_4MB) == 0);
    assert(ctx.y_base_units == 0x0400u);
    assert(ctx.y_step_units == 0x1000u);
    assert(ctx.c_base_units == 0x8400u);
    assert(ctx.c_step_units == 0x0800u);
    assert(ctx.num_dpb_frames == 4u);

    OpenAvcFrame f;
    memset(&f, 0, sizeof(f));
    avc_edram_fill_frame_addrs(&ctx, 0, &f);
    assert(f.y_even_top == 0x40002000u);
    assert(f.y_even_bot == 0x40202000u);
    assert(f.y_odd_top  == 0x4000a000u);
    assert(f.y_odd_bot  == 0x4020a000u);

    /* 720x480, 3 refs, Slim Mode 5 */
    assert(avc_edram_configure(&ctx, 720, 480, 3, OPEN_AVC_EDRAM_MODE5_4MB) == 0);
    printf("[PASS] test_edram_geometry (480x272 y_step=0x%x c_base=0x%x)\n",
           ctx.y_step_units, ctx.c_base_units);
}

static void test_dpb_ipbb(void)
{
    OpenAvcCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    assert(avc_edram_configure(&ctx, 480, 272, 3, OPEN_AVC_EDRAM_MODE5_4MB) == 0);
    avc_dpb_reset(&ctx);

    ctx.sps.valid = 1;
    ctx.sps.profile_idc = 77; /* Main */
    ctx.sps.log2_max_frame_num_minus4 = 0;
    ctx.sps.poc_type = 0;
    ctx.sps.log2_max_pic_order_cnt_lsb_minus4 = 2; /* max_lsb = 64 */
    ctx.sps.num_ref_frames = 3;
    ctx.sps.pic_width_in_mbs = 30;
    ctx.sps.pic_height_in_mbs = 17;

    OpenAvcFrame out;
    int emitted_pocs[16];
    int n_out = 0;

    /* Decode order: I(poc=0), P(poc=6), B(poc=2), B(poc=4), P(poc=12), B(poc=8), B(poc=10) */
    struct { uint8_t st; uint8_t ntype; uint8_t nri; uint32_t fn; uint32_t lsb; } seq[] = {
        { AVC_SLICE_I, 5, 3, 0,  0 },
        { AVC_SLICE_P, 1, 2, 1,  6 },
        { AVC_SLICE_B, 1, 0, 2,  2 },
        { AVC_SLICE_B, 1, 0, 2,  4 },
        { AVC_SLICE_P, 1, 2, 2, 12 },
        { AVC_SLICE_B, 1, 0, 3,  8 },
        { AVC_SLICE_B, 1, 0, 3, 10 },
    };

    for (size_t i = 0; i < sizeof(seq)/sizeof(seq[0]); i++) {
        memset(&ctx.sh, 0, sizeof(ctx.sh));
        ctx.sh.slice_type = seq[i].st;
        ctx.sh.nal_unit_type = seq[i].ntype;
        ctx.sh.nal_ref_idc = seq[i].nri;
        ctx.sh.frame_num = seq[i].fn;
        ctx.sh.pic_order_cnt_lsb = seq[i].lsb;

        assert(avc_dpb_begin_picture(&ctx) == 0);
        avc_dpb_build_ref_lists(&ctx);

        if (seq[i].st == AVC_SLICE_B) {
            /* Verify B-frame has L0 = past, L1 = future */
            assert(ctx.ref_l0_cnt >= 1 && ctx.ref_l1_cnt >= 1);
            assert(ctx.dpb[ctx.ref_l0[0]].poc < ctx.dpb[ctx.cur_slot].poc);
            assert(ctx.dpb[ctx.ref_l1[0]].poc > ctx.dpb[ctx.cur_slot].poc);
        }

        int r = avc_dpb_finish_picture(&ctx, &out);
        if (r > 0) emitted_pocs[n_out++] = out.poc;
    }

    while (avc_dpb_flush_one(&ctx, &out) > 0) {
        emitted_pocs[n_out++] = out.poc;
    }

    assert(n_out == 7);
    int expected[7] = { 0, 2, 4, 6, 8, 10, 12 };
    for (int i = 0; i < 7; i++) {
        assert(emitted_pocs[i] == expected[i]);
    }
    printf("[PASS] test_dpb_ipbb (display order POCs: 0, 2, 4, 6, 8, 10, 12)\n");
}

int main(void)
{
    test_dma_addr();
    test_edram_geometry();
    test_dpb_ipbb();
    printf("ALL HOST TESTS PASSED!\n");
    return 0;
}
