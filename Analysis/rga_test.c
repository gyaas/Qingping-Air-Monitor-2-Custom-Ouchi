/* RGA blit test: NV12 1920x1080 -> NV12 640x360, virAddr mode.
 * ASCII only. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

typedef struct rga_rect {
 int xoffset, yoffset, width, height, wstride, hstride, format, size;
} rga_rect_t;
typedef struct rga_nn { int f, sr, sg, sb, orr, og, ob; } rga_nn_t;
typedef struct rga_dither { int en, mode, l0l, l0h, l1l, l1h; } rga_dither_t;
typedef struct rga_info {
 int fd;
 void *virAddr;
 void *phyAddr;
 unsigned hnd;
 int format;
 rga_rect_t rect;
 unsigned int blend;
 int bufferSize;
 int rotation;
 int color;
 int testLog;
 int mmuFlag;
 int colorkey_en, colorkey_mode, colorkey_max, colorkey_min;
 int scale_mode;
 int color_space_mode;
 int sync_mode;
 rga_nn_t nn;
 rga_dither_t dither;
 int rop_code;
 int rd_mode;
 unsigned short is_10b_compact, is_10b_endian;
 int in_fence_fd, out_fence_fd;
 int core, priority;
 unsigned short enable;
 int handle;
 char reserve[1024];
} rga_info_t;

int c_RkRgaInit(void);
int c_RkRgaBlit(rga_info_t *src, rga_info_t *dst, rga_info_t *src1);

/* RK_FORMAT_YCbCr_420_SP = 0x10? verify via test output */
#define FMT_NV12 0xa00

static double now_s(void) {
 struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
 return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
 int fmt = argc > 1 ? strtol(argv[1], NULL, 0) : FMT_NV12;
 int sw = 1920, sh = 1080, dw = 640, dh = 360;
 uint8_t *src = malloc(sw * sh * 3 / 2);
 uint8_t *dst = malloc(dw * dh * 3 / 2);
 memset(src, 128, sw * sh); /* Y gray */
 memset(src + sw * sh, 128, sw * sh / 2); /* UV neutral */
 memset(dst, 0, dw * dh * 3 / 2);
 int ret = c_RkRgaInit();
 printf("init ret=%d fmt=0x%x\n", ret, fmt);
 rga_info_t s, d;
 memset(&s, 0, sizeof(s)); memset(&d, 0, sizeof(d));
 s.fd = -1; s.virAddr = src; s.format = fmt; s.mmuFlag = 1;
 s.rect.width = sw; s.rect.height = sh;
 s.rect.wstride = sw; s.rect.hstride = sh; s.rect.format = fmt;
 d.fd = -1; d.virAddr = dst; d.format = fmt; d.mmuFlag = 1;
 d.rect.width = dw; d.rect.height = dh;
 d.rect.wstride = dw; d.rect.hstride = dh; d.rect.format = fmt;
 double t0 = now_s();
 int n = 100, ok = 0;
 for (int i = 0; i < n; i++) {
 ret = c_RkRgaBlit(&s, &d, NULL);
 if (ret == 0) ok++;
 else { printf("blit %d ret=%d\n", i, ret); break; }
 }
 double dt = now_s() - t0;
 printf("ok=%d/%d time=%.3fs fps=%.1f dstY[0]=%d dstY[mid]=%d dstUV[0]=%d\n",
 ok, n, dt, ok / dt, dst[0], dst[dw * dh / 2], dst[dw * dh]);
 return 0;
}
