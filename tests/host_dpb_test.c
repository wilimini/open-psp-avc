/*
 * host_dpb_test.c - Host-side unit tests for open-psp-avc DPB, POC, RefList,
 * EDRAM pool geometry (Mode 5 Slim & Mode 0 Phat), hw_ref_codes 0xff sentinel,
 * multi-GOP IDR ordering, B-pyramid DPB management, and Stream DMA addressing.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "open_avc.h"
#include "avc_asic.h"
#include "avc_internal.h"

static void test_dma_addr(void)
{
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
    assert(f.y_even_top == 0xa0002000u);
    assert(f.y_odd_top  == 0xa0202000u);
    assert(f.y_even_bot == 0xa000a000u);
    assert(f.y_odd_bot  == 0xa020a000u);

    /* 720x480, 3 refs, Slim Mode 5 (matches Sony g_avc_pool_table) */
    assert(avc_edram_configure(&ctx, 720, 480, 3, OPEN_AVC_EDRAM_MODE5_4MB) == 0);
    assert(ctx.y_base_units == 0x0400u);
    assert(ctx.y_step_units == 0x2b40u);
    assert(ctx.c_base_units == 0x15e00u);
    assert(ctx.c_step_units == 0x15c0u);

    /* Mode 0 (2 MiB Phat) high-unit bit splitting (me_t2img.img 0x88366fb0) */
    assert(avc_edram_configure(&ctx, 480, 272, 3, OPEN_AVC_EDRAM_MODE0_2MB) == 0);
    assert(avc_edram_unit_to_uncached(&ctx, 0x0400u, 0)  == 0xa0002000u);
    assert(avc_edram_unit_to_uncached(&ctx, 0x0400u, 1)  == 0xa0082000u);
    assert(avc_edram_unit_to_uncached(&ctx, 0x15e00u, 0) == 0xa012f000u);
    assert(avc_edram_unit_to_uncached(&ctx, 0x15e00u, 1) == 0xa01af000u);

    printf("[PASS] test_edram_geometry (Mode 5 + Mode 0 bit-exact)\n");
}

static void init_test_sps(OpenAvcCtx *ctx, uint8_t num_refs)
{
    memset(ctx, 0, sizeof(*ctx));
    assert(avc_edram_configure(ctx, 480, 272, 3, OPEN_AVC_EDRAM_MODE5_4MB) == 0);
    avc_dpb_reset(ctx);
    ctx->sps.valid = 1;
    ctx->sps.profile_idc = 77; /* Main */
    ctx->sps.log2_max_frame_num_minus4 = 0;
    ctx->sps.poc_type = 0;
    ctx->sps.log2_max_pic_order_cnt_lsb_minus4 = 2; /* max_lsb = 64 */
    ctx->sps.num_ref_frames = num_refs;
    ctx->sps.pic_width_in_mbs = 30;
    ctx->sps.pic_height_in_mbs = 17;
}

static void test_dpb_ipbb_and_ref_sentinel(void)
{
    OpenAvcCtx ctx;
    init_test_sps(&ctx, 3);

    OpenAvcFrame out;
    int emitted_pocs[16];
    int n_out = 0;

    /* Decode order: I(0), P(6), B(2), B(4), P(12), B(8), B(10) */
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

        /* Verify 0xff sentinel for unused entries in hw_ref_codes */
        if (seq[i].st == AVC_SLICE_I) {
            for (int w = 0; w < 16; w++) assert(ctx.hw_ref_codes[w] == 0xffffffffu);
        } else if (i == 1) {
            /* P(6): 1 ref in L0 (slot 0 -> code 0), remaining bytes 0xff */
            assert(ctx.hw_ref_codes[0] == 0xffffff00u);
            assert(ctx.hw_ref_codes[1] == 0xffffffffu);
            assert(ctx.hw_ref_codes[8] == 0xffffffffu);
        }

        if (seq[i].st == AVC_SLICE_B) {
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
    for (int i = 0; i < 7; i++) assert(emitted_pocs[i] == expected[i]);
    printf("[PASS] test_dpb_ipbb_and_ref_sentinel\n");
}

static void test_dpb_multi_gop_second_idr(void)
{
    OpenAvcCtx ctx;
    init_test_sps(&ctx, 2);

    OpenAvcFrame out;
    int emitted_pocs[16];
    int emitted_idr[16];
    int n_out = 0;

    /* Two consecutive GOPs with B-frames: prior GOP's P(4) must output before 2nd IDR(0) */
    struct { uint8_t st; uint8_t ntype; uint8_t nri; uint32_t fn; uint32_t lsb; } seq[] = {
        { AVC_SLICE_I, 5, 3, 0, 0 }, /* GOP 1 IDR */
        { AVC_SLICE_P, 1, 2, 1, 4 }, /* GOP 1 P(4) */
        { AVC_SLICE_B, 1, 0, 2, 2 }, /* GOP 1 B(2) */
        { AVC_SLICE_I, 5, 3, 0, 0 }, /* GOP 2 IDR (no_output_of_prior=0) */
        { AVC_SLICE_P, 1, 2, 1, 4 }, /* GOP 2 P(4) */
        { AVC_SLICE_B, 1, 0, 2, 2 }, /* GOP 2 B(2) */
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
        int r = avc_dpb_finish_picture(&ctx, &out);
        if (r > 0) {
            emitted_pocs[n_out] = out.poc;
            emitted_idr[n_out]  = out.is_idr;
            n_out++;
        }
    }
    while (avc_dpb_flush_one(&ctx, &out) > 0) {
        emitted_pocs[n_out] = out.poc;
        emitted_idr[n_out]  = out.is_idr;
        n_out++;
    }

    assert(n_out == 6);
    int exp_poc[6] = { 0, 2, 4, 0, 2, 4 };
    int exp_idr[6] = { 1, 0, 0, 1, 0, 0 };
    for (int i = 0; i < 6; i++) {
        assert(emitted_pocs[i] == exp_poc[i]);
        assert(emitted_idr[i]  == exp_idr[i]);
    }
    printf("[PASS] test_dpb_multi_gop_second_idr\n");
}

static void test_dpb_b_pyramid(void)
{
    OpenAvcCtx ctx;
    init_test_sps(&ctx, 3);

    OpenAvcFrame out;
    int emitted_pocs[16];
    int n_out = 0;

    /* 2-level B-pyramid: I(0), P(8), B_ref(4), B(2), B(6), P(16), B_ref(12), B(10), B(14) */
    struct { uint8_t st; uint8_t ntype; uint8_t nri; uint32_t fn; uint32_t lsb; } seq[] = {
        { AVC_SLICE_I, 5, 3, 0,  0 },
        { AVC_SLICE_P, 1, 2, 1,  8 },
        { AVC_SLICE_B, 1, 2, 2,  4 }, /* reference B */
        { AVC_SLICE_B, 1, 0, 3,  2 },
        { AVC_SLICE_B, 1, 0, 3,  6 },
        { AVC_SLICE_P, 1, 2, 3, 16 },
        { AVC_SLICE_B, 1, 2, 4, 12 }, /* reference B */
        { AVC_SLICE_B, 1, 0, 5, 10 },
        { AVC_SLICE_B, 1, 0, 5, 14 },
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

    assert(n_out == 9);
    int expected[9] = { 0, 2, 4, 6, 8, 10, 12, 14, 16 };
    for (int i = 0; i < 9; i++) assert(emitted_pocs[i] == expected[i]);
    printf("[PASS] test_dpb_b_pyramid (display order POCs: 0..16)\n");
}

int main(void)
{
    test_dma_addr();
    test_edram_geometry();
    test_dpb_ipbb_and_ref_sentinel();
    test_dpb_multi_gop_second_idr();
    test_dpb_b_pyramid();
    printf("ALL HOST TESTS PASSED!\n");
    return 0;
}
