#!/usr/bin/env python3
"""Compare decoded YUV420P from PSP-3000 hardware against FFmpeg reference."""
import math
import sys

def compare(ref_path, hw_path, width, height):
    ref = open(ref_path, "rb").read()
    hw  = open(hw_path, "rb").read()
    y_sz = width * height
    uv_sz = (width // 2) * (height // 2)
    frame_sz = y_sz + 2 * uv_sz

    n_ref = len(ref) // frame_sz
    n_hw  = len(hw) // frame_sz
    n = min(n_ref, n_hw)
    print(f"ref_frames={n_ref} hw_frames={n_hw} comparing={n} ({width}x{height})")
    if n == 0:
        return 1

    all_exact = True
    for i in range(n):
        r = ref[i * frame_sz : (i + 1) * frame_sz]
        h = hw[i * frame_sz  : (i + 1) * frame_sz]
        if r == h:
            print(f"  frame {i:2d}: BIT-EXACT (0 byte diffs, PSNR=inf)")
        else:
            all_exact = False
            diffs = 0
            max_err = 0
            sse_y = sse_u = sse_v = 0
            for idx in range(frame_sz):
                d = abs(r[idx] - h[idx])
                if d:
                    diffs += 1
                    if d > max_err:
                        max_err = d
                    if idx < y_sz:
                        sse_y += d * d
                    elif idx < y_sz + uv_sz:
                        sse_u += d * d
                    else:
                        sse_v += d * d
            def psnr(sse, cnt):
                return float("inf") if sse == 0 else 10.0 * math.log10((255.0 * 255.0 * cnt) / sse)
            print(f"  frame {i:2d}: DIFFS={diffs}/{frame_sz} max_err={max_err} "
                  f"PSNR Y={psnr(sse_y, y_sz):.2f} U={psnr(sse_u, uv_sz):.2f} V={psnr(sse_v, uv_sz):.2f}")

    return 0 if (all_exact and n_ref == n_hw) else 2

if __name__ == "__main__":
    if len(sys.argv) != 5:
        print(f"Usage: {sys.argv[0]} ref.yuv hw.yuv width height")
        sys.exit(1)
    sys.exit(compare(sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])))
