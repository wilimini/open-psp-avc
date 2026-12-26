/*
 * hw_verify.c - Standalone PSP-3000 kernel-mode hardware verification for open-psp-avc
 *
 * Runs open-psp-avc directly on ME Custom Core (zero Sony me_t2img.img!),
 * decodes Annex-B H.264 stream from host0:/results/bench480/in.h264,
 * writes linear YUV420P output to host0:/results/bench480/out.yuv,
 * and logs per-frame timings & stats to host0:/results/bench480/hw_verify_res.txt.
 *
 * Pure kernel PRX: zero libc (-lc) or ForUser imports.
 */

#include <pspkernel.h>
#include <pspsdk.h>
#include <psputilsforkernel.h>
#include <me-core-mapper/hw-registers.h>
#include <custom_core_runtime.h>
#include <stdint.h>

#include "open_avc.h"

PSP_MODULE_INFO("open_avc_verify", 0x1000, 1, 0);
PSP_MAIN_THREAD_ATTR(0);

extern int sceSysconCtrlAvcPower(int power);

#define MAX_STREAM_SIZE  (512 * 1024)
#define MAX_AU_SIZE      (128 * 1024)
#define MAX_W            480
#define MAX_H            272
#define MAX_YUV_SIZE     (MAX_W * MAX_H * 3 / 2)
#define COL_MV_BUF_SIZE  (4 * ((MAX_W/16) * (MAX_H/16) * 72))

/* Dynamically allocated in Partition 2 (User RAM) to keep kernel BSS tiny */
static uint8_t *g_stream_buf = NULL;
static uint8_t *g_au_buf     = NULL;
static uint8_t *g_yuv_buf    = NULL;
static uint8_t *g_col_buf    = NULL;
static uint8_t *g_ctx_mem    = NULL;
static SceUID   g_mem_uid    = -1;

enum {
    JOB_CMD_INIT     = 1,
    JOB_CMD_DECODE   = 2,
    JOB_CMD_FLUSH    = 3,
    JOB_CMD_SHUTDOWN = 4
};

typedef struct __attribute__((aligned(64))) {
    uint32_t     cmd;
    OpenAvcCtx  *ctx;
    OpenAvcConfig cfg;
    uint32_t     au_phys;
    uint32_t     au_size;
    OpenAvcFrame frame;
    OpenAvcStats stats;
    uint8_t     *yuv_dst;
    int32_t      ret;
} VerifyJob;

static VerifyJob g_job __attribute__((aligned(64)));

/* Self-contained memory/log helpers (zero libc dependency) */
static void k_memset(void *dst, uint8_t val, size_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n--) *p++ = val;
}

static void k_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static char g_log[16384];
static int  g_log_len = 0;

static void log_ch(char c)
{
    if (g_log_len < (int)sizeof(g_log) - 1) {
        g_log[g_log_len++] = c;
        g_log[g_log_len] = '\0';
    }
}

static void log_str(const char *s)
{
    while (*s) log_ch(*s++);
}

static void log_u32(uint32_t v)
{
    char tmp[16];
    int n = 0;
    if (v == 0) { log_ch('0'); return; }
    while (v > 0 && n < 16) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n--) log_ch(tmp[n]);
}

static void log_i32(int32_t v)
{
    if (v < 0) {
        log_ch('-');
        log_u32((uint32_t)(-(v + 1)) + 1u);
    } else {
        log_u32((uint32_t)v);
    }
}

static void log_hex(uint32_t v, int digits)
{
    static const char hex[] = "0123456789abcdef";
    for (int i = digits - 1; i >= 0; i--) {
        log_ch(hex[(v >> (i * 4)) & 0xfu]);
    }
}

/* ---- ME-side worker (called once per customCoreSubmit) ---- */
static int me_worker(int arg, void *job_ptr)
{
    (void)arg;
    VerifyJob *j = (VerifyJob *)customCoreUncachedAddress((uintptr_t)job_ptr);

    if (j->cmd == JOB_CMD_INIT) {
        j->ret = open_avc_init(j->ctx, &j->cfg);
        open_avc_get_stats(j->ctx, &j->stats);
    } else if (j->cmd == JOB_CMD_DECODE) {
        int r = open_avc_decode_au(j->ctx, j->au_phys, j->au_size, &j->frame);
        j->ret = r;
        open_avc_get_stats(j->ctx, &j->stats);
        if (r > 0 && j->frame.valid && j->yuv_dst) {
            uint32_t w = j->frame.width;
            uint32_t h = j->frame.height;
            uint8_t *dst_y  = (uint8_t *)customCoreUncachedAddress((uintptr_t)j->yuv_dst);
            uint8_t *dst_cb = dst_y + w * h;
            uint8_t *dst_cr = dst_cb + (w >> 1) * (h >> 1);
            open_avc_detile_yuv420p(&j->frame, dst_y, w, dst_cb, w >> 1, dst_cr, w >> 1);
        }
    } else if (j->cmd == JOB_CMD_FLUSH) {
        int r = open_avc_flush(j->ctx, &j->frame);
        j->ret = r;
        open_avc_get_stats(j->ctx, &j->stats);
        if (r > 0 && j->frame.valid && j->yuv_dst) {
            uint32_t w = j->frame.width;
            uint32_t h = j->frame.height;
            uint8_t *dst_y  = (uint8_t *)customCoreUncachedAddress((uintptr_t)j->yuv_dst);
            uint8_t *dst_cb = dst_y + w * h;
            uint8_t *dst_cr = dst_cb + (w >> 1) * (h >> 1);
            open_avc_detile_yuv420p(&j->frame, dst_y, w, dst_cb, w >> 1, dst_cr, w >> 1);
        }
    } else if (j->cmd == JOB_CMD_SHUTDOWN) {
        open_avc_shutdown(j->ctx);
        j->ret = 0;
    }

    __asm__ volatile("sync" ::: "memory");
    return 0;
}

static int wait_state(unsigned state)
{
    unsigned begin = sceKernelGetSystemTimeLow();
    while (customCoreStatus().state != state) {
        if (sceKernelGetSystemTimeLow() - begin > 1000000u) return -2;
        sceKernelDelayThread(100);
    }
    return 0;
}

static uint32_t submit_and_wait(void)
{
    sceKernelDcacheWritebackInvalidateAll();
    uint32_t t0 = sceKernelGetSystemTimeLow();
    customCoreSubmit((MeJob *)&g_job);
    while (customCoreStatus().command != CORE_IDLE) {
        if (sceKernelGetSystemTimeLow() - t0 > 3000000u) break;
        sceKernelDelayThread(50);
    }
    uint32_t dt = sceKernelGetSystemTimeLow() - t0;
    sceKernelDcacheWritebackInvalidateAll();
    return dt;
}

/* ---- Annex-B AU splitter ---- */
static int find_start_code(const uint8_t *buf, int pos, int len, int *sc_len)
{
    for (int i = pos; i + 3 <= len; i++) {
        if (buf[i] == 0 && buf[i+1] == 0) {
            if (buf[i+2] == 1) { *sc_len = 3; return i; }
            if (i + 4 <= len && buf[i+2] == 0 && buf[i+3] == 1) { *sc_len = 4; return i; }
        }
    }
    return -1;
}

static int next_access_unit(const uint8_t *buf, int len, int *pos,
                            const uint8_t **au_ptr, int *au_len)
{
    int p = *pos;
    if (p >= len) return 0;

    int sc_len = 0;
    int start = find_start_code(buf, p, len, &sc_len);
    if (start < 0) return 0;

    int cur = start;
    int seen_vcl = 0;

    for (;;) {
        int nal_hdr_pos = cur + sc_len;
        if (nal_hdr_pos >= len) break;
        uint8_t ntype = buf[nal_hdr_pos] & 0x1fu;
        int is_vcl = (ntype == 1 || ntype == 5);

        int next_sc_len = 0;
        int next = find_start_code(buf, nal_hdr_pos + 1, len, &next_sc_len);
        if (next < 0) {
            cur = len;
            break;
        }
        if (is_vcl) seen_vcl = 1;
        if (seen_vcl) {
            cur = next;
            break;
        }
        cur = next;
        sc_len = next_sc_len;
    }

    *au_ptr = buf + start;
    *au_len = cur - start;
    *pos = cur;
    return (*au_len > 0) ? 1 : 0;
}

static int main_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;

    log_str("=== open-psp-avc hardware verify ===\n");

    /* Extra MAX_AU_SIZE slack guarantees g_au_buf never crosses a 4 MiB DMA window */
    uint32_t au_slot_bytes = (MAX_AU_SIZE + 1023u) & ~511u;
    uint32_t total_alloc = MAX_STREAM_SIZE + au_slot_bytes * 2u + MAX_YUV_SIZE +
                           COL_MV_BUF_SIZE + 65536u + 4096u;
    g_mem_uid = sceKernelAllocPartitionMemory(2, "open_avc_buf", PSP_SMEM_Low, total_alloc, NULL);
    if (g_mem_uid < 0) {
        log_str("ERR: alloc "); log_u32(total_alloc);
        log_str(" failed: 0x"); log_hex((uint32_t)g_mem_uid, 8); log_ch('\n');
        goto write_log;
    }
    uintptr_t base = ((uintptr_t)sceKernelGetBlockHeadAddr(g_mem_uid) + 511u) & ~(uintptr_t)511u;
    uintptr_t au_addr = base;
    if (((au_addr ^ (au_addr + au_slot_bytes - 1u)) & 0x0fc00000u) != 0u) {
        au_addr = (au_addr + 0x00400000u) & ~(uintptr_t)0x003fffffu;
    }
    g_au_buf     = (uint8_t *)au_addr;
    base         = au_addr + au_slot_bytes;
    g_stream_buf = (uint8_t *)base; base += MAX_STREAM_SIZE;
    g_yuv_buf    = (uint8_t *)base; base += (MAX_YUV_SIZE + 63u) & ~(uintptr_t)63u;
    g_col_buf    = (uint8_t *)base; base += (COL_MV_BUF_SIZE + 63u) & ~(uintptr_t)63u;
    g_ctx_mem    = (uint8_t *)base;

    if (open_avc_ctx_size() > 65536u) {
        log_str("ERR: ctx_size "); log_u32((uint32_t)open_avc_ctx_size());
        log_str(" > 65536\n");
        goto write_log;
    }

    SceUID fd_in = sceIoOpen("host0:/results/bench480/in.h264", PSP_O_RDONLY, 0);
    if (fd_in < 0) {
        log_str("ERR: open in.h264 failed: 0x"); log_hex((uint32_t)fd_in, 8); log_ch('\n');
        goto write_log;
    }
    int stream_len = sceIoRead(fd_in, g_stream_buf, MAX_STREAM_SIZE);
    sceIoClose(fd_in);
    log_str("Loaded in.h264: "); log_i32(stream_len);
    log_str(" bytes (ctx="); log_u32((uint32_t)open_avc_ctx_size()); log_str(" B)\n");

    /* Power on AVC ASIC & release reset */
    int pwr = sceSysconCtrlAvcPower(1);
    int intr = sceKernelCpuSuspendIntr();
    hw(0xbc100070) |= 0x04u; __asm__ volatile("sync" ::: "memory");
    hw(0xbc10004c) &= ~0x20u; __asm__ volatile("sync" ::: "memory");
    sceKernelCpuResumeIntr(intr);
    sceKernelDelayThread(1000);
    sceKernelDcacheWritebackInvalidateAll();

    CustomCoreBoot boot;
    int start_ret = customCoreStart((uint32_t)(uintptr_t)me_worker, &boot);
    int ready_ret = (start_ret == 0) ? wait_state(CORE_READY) : -99;
    log_str("pwr="); log_i32(pwr);
    log_str(" start="); log_i32(start_ret);
    log_str(" ready="); log_i32(ready_ret); log_ch('\n');

    if (start_ret == 0 && ready_ret == 0) {
        OpenAvcCtx *me_ctx = (OpenAvcCtx *)customCoreUncachedAddress((uintptr_t)g_ctx_mem);
        void *me_col       = (void *)customCoreUncachedAddress((uintptr_t)g_col_buf);

        k_memset(&g_job, 0, sizeof(g_job));
        g_job.cmd = JOB_CMD_INIT;
        g_job.ctx = me_ctx;
        g_job.cfg.max_width       = MAX_W;
        g_job.cfg.max_height      = MAX_H;
        g_job.cfg.max_refs        = 3;
        g_job.cfg.edram_mode      = OPEN_AVC_EDRAM_MODE5_4MB;
        g_job.cfg.dma_window_phys = ((uint32_t)(uintptr_t)g_au_buf) & 0x0fc00000u;
        g_job.cfg.col_mv_buf      = me_col;
        g_job.cfg.col_mv_buf_size = COL_MV_BUF_SIZE;

        submit_and_wait();
        log_str("open_avc_init: ret="); log_i32(g_job.ret);
        log_str(" au_buf=0x"); log_hex((uint32_t)(uintptr_t)g_au_buf, 8);
        log_str(" win=0x"); log_hex(g_job.cfg.dma_window_phys, 8); log_ch('\n');

        if (g_job.ret == 0) {
            SceUID fd_out = sceIoOpen("host0:/results/bench480/out.yuv",
                                      PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);

            int pos = 0;
            const uint8_t *au_ptr = NULL;
            int au_len = 0;
            int au_idx = 0;
            int out_frames = 0;
            uint32_t total_us = 0;

            while (next_access_unit(g_stream_buf, stream_len, &pos, &au_ptr, &au_len)) {
                if (au_len > MAX_AU_SIZE) {
                    log_str("ERR: AU too large\n");
                    break;
                }
                k_memcpy(g_au_buf, au_ptr, (size_t)au_len);
                k_memset(g_au_buf + au_len, 0, 32);

                g_job.cmd     = JOB_CMD_DECODE;
                g_job.ctx     = me_ctx;
                g_job.au_phys = ((uint32_t)(uintptr_t)g_au_buf) & 0x0fffffffu;
                g_job.au_size = (uint32_t)au_len;
                g_job.yuv_dst = g_yuv_buf;
                g_job.ret     = -99;

                uint32_t dt = submit_and_wait();
                total_us += dt;

                log_str("AU "); log_i32(au_idx);
                log_str(": len="); log_i32(au_len);
                log_str(" ret="); log_i32(g_job.ret);
                log_str(" err="); log_u32(g_job.stats.last_error);
                log_str(" 0002="); log_hex(g_job.stats.hw_status_0002, 4);
                log_str(" dt="); log_u32(dt);
                log_str(" us | out="); log_u32(g_job.frame.valid);
                log_ch(' '); log_u32(g_job.frame.width);
                log_ch('x'); log_u32(g_job.frame.height);
                log_str(" poc="); log_i32(g_job.frame.poc);
                log_str(" type="); log_u32(g_job.frame.slice_type); log_ch('\n');

                if (g_job.ret < 0) break;

                if (g_job.ret > 0 && g_job.frame.valid) {
                    out_frames++;
                    if (fd_out >= 0) {
                        uint32_t yuv_bytes = g_job.frame.width * g_job.frame.height * 3u / 2u;
                        sceIoWrite(fd_out, g_yuv_buf, yuv_bytes);
                    }
                }
                au_idx++;
            }

            /* Flush remaining reordered frames */
            for (;;) {
                g_job.cmd     = JOB_CMD_FLUSH;
                g_job.ctx     = me_ctx;
                g_job.yuv_dst = g_yuv_buf;
                g_job.ret     = 0;
                submit_and_wait();
                if (g_job.ret <= 0 || !g_job.frame.valid) break;
                out_frames++;
                if (fd_out >= 0) {
                    uint32_t yuv_bytes = g_job.frame.width * g_job.frame.height * 3u / 2u;
                    sceIoWrite(fd_out, g_yuv_buf, yuv_bytes);
                }
                log_str("FLUSH: "); log_u32(g_job.frame.width);
                log_ch('x'); log_u32(g_job.frame.height);
                log_str(" poc="); log_i32(g_job.frame.poc);
                log_str(" type="); log_u32(g_job.frame.slice_type); log_ch('\n');
            }

            if (fd_out >= 0) sceIoClose(fd_out);

            log_str("DONE: aus="); log_i32(au_idx);
            log_str(" out_frames="); log_i32(out_frames);
            log_str(" total_us="); log_u32(total_us);
            log_str(" avg_us=");
            log_u32(au_idx > 0 ? (total_us / (uint32_t)au_idx) : 0u);
            log_ch('\n');

            g_job.cmd = JOB_CMD_SHUTDOWN;
            g_job.ctx = me_ctx;
            submit_and_wait();
        }

        customCoreStop();
        wait_state(CORE_STOPPED);
        customCoreRestore();
    } else if (start_ret == 0) {
        customCoreRestore();
    }

    /* Power down AVC ASIC cleanly */
    intr = sceKernelCpuSuspendIntr();
    hw(0xbc10004c) |= 0x20u; __asm__ volatile("sync" ::: "memory");
    hw(0xbc100070) &= ~0x04u; __asm__ volatile("sync" ::: "memory");
    sceKernelCpuResumeIntr(intr);
    sceSysconCtrlAvcPower(0);

write_log:
    {
        SceUID fd = sceIoOpen("host0:/results/bench480/hw_verify_res.txt",
                              PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        if (fd >= 0) {
            sceIoWrite(fd, g_log, g_log_len);
            sceIoClose(fd);
        }
    }
    if (g_mem_uid >= 0) {
        sceKernelFreePartitionMemory(g_mem_uid);
        g_mem_uid = -1;
    }

    sceKernelExitDeleteThread(0);
    return 0;
}

int module_start(SceSize args, void *argp)
{
    (void)args; (void)argp;
    SceUID thid = sceKernelCreateThread("open_avc_verify", main_thread, 0x20, 0x8000, 0, NULL);
    if (thid >= 0) {
        sceKernelStartThread(thid, 0, NULL);
    }
    return 0;
}

int module_stop(SceSize args, void *argp)
{
    (void)args; (void)argp;
    return 0;
}
