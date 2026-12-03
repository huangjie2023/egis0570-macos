/*
 * fpsift.c - 精简 SIFT (纯 C99, 仅依赖 libm)
 * 移植思路来自 libfprint-egis0570 / OpenCV SIFT:
 *   DoG 尺度空间极值 -> 亚像素定位 -> 主方向 -> 128维描述子
 *   匹配: 欧氏距离 + 0.70 ratio test + RANSAC(旋转/平移/尺度) + 双向取小
 */
#include "fpsift.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PI 3.14159265358979323846

/* ---------- PGM ---------- */
int img_load(const char *path, Image *im) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char m1, m2;
    if (fscanf(f, "%c%c", &m1, &m2) != 2 || m1 != 'P') { fclose(f); return -1; }
    int w, h, maxv;
    if (fscanf(f, "%d %d %d", &w, &h, &maxv) != 3) { fclose(f); return -1; }
    if (w <= 0 || h <= 0 || w > 100000 || h > 100000) { fclose(f); return -1; }
    im->w = w; im->h = h;
    im->p = (uint8_t *)malloc((size_t)w * h);
    if (!im->p) { fclose(f); return -1; }
    fgetc(f); /* 吃掉 maxval 后的空白 */
    if (m2 == '5') {
        if (fread(im->p, 1, (size_t)w * h, f) != (size_t)w * h) { fclose(f); free(im->p); return -1; }
    } else if (m2 == '2') {
        int v;
        for (int i = 0; i < w * h; i++) {
            if (fscanf(f, "%d", &v) != 1) { fclose(f); free(im->p); return -1; }
            im->p[i] = (uint8_t)(v > 255 ? 255 : v);
        }
    } else { fclose(f); free(im->p); return -1; }
    fclose(f);
    return 0;
}

int img_save(const char *path, const Image *im) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P5\n%d %d\n255\n", im->w, im->h);
    fwrite(im->p, 1, (size_t)im->w * im->h, f);
    fclose(f);
    return 0;
}

void img_free(Image *im) { free(im->p); im->p = NULL; im->w = im->h = 0; }

/* ---------- 预处理: 百分位对比度归一化 + crop + 2x 放大 ---------- */
static int cmp_u8(const void *a, const void *b) {
    unsigned char x = *(const unsigned char *)a, y = *(const unsigned char *)b;
    return (x > y) - (x < y);
}

int preprocess(const Image *raw, Image *out) {
    int crop = 3;
    int bw = raw->w - 2 * crop, bh = raw->h - 2 * crop;
    if (bw < 16 || bh < 16) return -1;

    /* 1% / 99% 百分位 */
    size_t n = (size_t)raw->w * raw->h;
    uint8_t *copy = (uint8_t *)malloc(n);
    if (!copy) return -1;
    memcpy(copy, raw->p, n);
    qsort(copy, n, 1, cmp_u8);
    int lo = copy[n / 100], hi = copy[n - n / 100 - 1];
    free(copy);
    if (hi - lo < 16) { lo = 0; hi = 255; }

    out->w = bw * 2; out->h = bh * 2;
    out->p = (uint8_t *)malloc((size_t)out->w * out->h);
    if (!out->p) return -1;

    for (int y = 0; y < out->h; y++) {
        for (int x = 0; x < out->w; x++) {
            /* 双线性采样, 源坐标 = (x+0.5)/2 - 0.5 + crop */
            double sx = (x + 0.5) * 0.5 - 0.5 + crop;
            double sy = (y + 0.5) * 0.5 - 0.5 + crop;
            int x0 = (int)floor(sx), y0 = (int)floor(sy);
            double fx = sx - x0, fy = sy - y0;
            if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
            if (x0 > raw->w - 2) x0 = raw->w - 2;
            if (y0 > raw->h - 2) y0 = raw->h - 2;
            double v = raw->p[y0*raw->w + x0] * (1-fx)*(1-fy)
                     + raw->p[y0*raw->w + x0+1] * fx*(1-fy)
                     + raw->p[(y0+1)*raw->w + x0] * (1-fx)*fy
                     + raw->p[(y0+1)*raw->w + x0+1] * fx*fy;
            double g = (v - lo) * 255.0 / (hi - lo);
            if (g < 0) g = 0; if (g > 255) g = 255;
            out->p[y*out->w + x] = (uint8_t)g;
        }
    }
    return 0;
}

/* ---------- 高斯模糊(可分离) ---------- */
static double *gaussian_blur(const Image *src, double sigma) {
    int r = (int)(3.0 * sigma); if (r < 1) r = 1;
    int k = 2 * r + 1;
    double *ker = (double *)malloc(k * sizeof(double));
    double sum = 0;
    for (int i = -r; i <= r; i++) { double v = exp(-(i*i)/(2*sigma*sigma)); ker[i+r] = v; sum += v; }
    for (int i = 0; i < k; i++) ker[i] /= sum;

    double *tmp = (double *)malloc((size_t)src->w * src->h * sizeof(double));
    double *out = (double *)malloc((size_t)src->w * src->h * sizeof(double));
    for (int y = 0; y < src->h; y++) {
        for (int x = 0; x < src->w; x++) {
            double a = 0;
            for (int i = -r; i <= r; i++) {
                int xx = x + i; if (xx < 0) xx = 0; if (xx >= src->w) xx = src->w - 1;
                a += src->p[y*src->w + xx] * ker[i+r];
            }
            tmp[y*src->w + x] = a;
        }
    }
    for (int y = 0; y < src->h; y++) {
        for (int x = 0; x < src->w; x++) {
            double a = 0;
            for (int i = -r; i <= r; i++) {
                int yy = y + i; if (yy < 0) yy = 0; if (yy >= src->h) yy = src->h - 1;
                a += tmp[yy*src->w + x] * ker[i+r];
            }
            out[y*src->w + x] = a;
        }
    }
    free(tmp); free(ker);
    return out;
}

/* 浮点图级联模糊 */
static double *gaussian_blur_f(const double *src, int w, int h, double sigma) {
    int r = (int)(3.0*sigma); if (r<1) r=1;
    int k = 2*r+1;
    double *ker = (double*)malloc(k*sizeof(double)), sum=0;
    for (int i=-r; i<=r; i++) { double v=exp(-(i*i)/(2*sigma*sigma)); ker[i+r]=v; sum+=v; }
    for (int i=0;i<k;i++) ker[i]/=sum;
    size_t n=(size_t)w*h;
    double *tmp=(double*)malloc(n*sizeof(double)), *out=(double*)malloc(n*sizeof(double));
    for (int y=0;y<h;y++) for (int x=0;x<w;x++) {
        double a=0;
        for (int i=-r;i<=r;i++) { int xx=x+i; if(xx<0)xx=0; if(xx>=w)xx=w-1; a+=src[y*w+xx]*ker[i+r]; }
        tmp[y*w+x]=a;
    }
    for (int y=0;y<h;y++) for (int x=0;x<w;x++) {
        double a=0;
        for (int i=-r;i<=r;i++) { int yy=y+i; if(yy<0)yy=0; if(yy>=h)yy=h-1; a+=tmp[yy*w+x]*ker[i+r]; }
        out[y*w+x]=a;
    }
    free(tmp); free(ker); return out;
}

static void downsample_half(const Image *src, Image *dst) {
    dst->w = src->w / 2; dst->h = src->h / 2;
    dst->p = (uint8_t *)malloc((size_t)dst->w * dst->h);
    for (int y = 0; y < dst->h; y++)
        for (int x = 0; x < dst->w; x++)
            dst->p[y*dst->w + x] = src->p[(2*y)*src->w + 2*x];
}

/* ---------- 尺度空间 ---------- */
#define OCTAVES 4
#define SCALES 5            /* 每 octave 高斯层数, DoG 层 = SCALES-1 */
#define SIGMA0 1.6
#define CONTRAST_TH 5.0     /* DoG 幅值阈值(0-255 域), 实测 DoG 峰值约 15 */
#define EDGE_RATIO 10.0
#define RATIO_TEST 0.90   /* 简化描述子区分度低于完整SIFT, 放宽ratio, 靠RANSAC剔除误匹配 */
#define MAX_FEAT 1500
#define MIN_FEAT 8

typedef struct {
    double *g[SCALES];     /* 高斯层(浮点) */
    double *dog[SCALES-1]; /* 差分层 */
    int w, h;
} Octave;

static void build_octave(const Image *base, Octave *oc) {
    oc->w = base->w; oc->h = base->h;
    size_t n = (size_t)base->w * base->h;
    /* base 已带 sigma≈0.5, 补到 SIGMA0 */
    double s0 = sqrt(SIGMA0*SIGMA0 - 0.25);
    /* 级联模糊: 每层从上一层增量模糊, DoG 才有足够幅值 */
    Image cur; cur.w=base->w; cur.h=base->h; cur.p=(uint8_t*)malloc(n);
    memcpy(cur.p, base->p, n);
    /* 第 0 层 */
    double *g0 = gaussian_blur(&cur, s0);
    free(cur.p);
    /* 用浮点图做后续级联: 需要一个接受 double 输入的模糊 */
    oc->g[0] = g0;
    double prior = SIGMA0;
    for (int s = 1; s < SCALES; s++) {
        double sig_total = SIGMA0 * pow(2.0, (double)s / (SCALES-1));
        double step = sqrt(sig_total*sig_total - prior*prior);
        oc->g[s] = gaussian_blur_f(oc->g[s-1], base->w, base->h, step);
        prior = sig_total;
    }
    for (int s = 0; s < SCALES-1; s++) {
        oc->dog[s] = (double *)malloc(n * sizeof(double));
        for (size_t i = 0; i < n; i++) oc->dog[s][i] = oc->g[s+1][i] - oc->g[s][i];
    }
}

static void free_octave(Octave *oc, int built) {
    for (int s = 0; s < SCALES && s < built; s++) {
        free(oc->g[s]); oc->g[s] = NULL;
        if (s < SCALES-1) { free(oc->dog[s]); oc->dog[s] = NULL; }
    }
}

/* 在 DoG 层 d 上判断 (x,y) 是否为 26 邻域极值 */
static int is_extremum(Octave *oc, int d, int x, int y) {
    double *cur = oc->dog[d];
    double v = cur[y*oc->w + x];
    double *lo = oc->dog[d-1], *hi = oc->dog[d+1];
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            int yy = y + dy, xx = x + dx;
            double va = cur[yy*oc->w + xx];
            double vb = lo[yy*oc->w + xx];
            double vc = hi[yy*oc->w + xx];
            if (v > 0) { if (v <= va || v <= vb || v <= vc) return 0; }
            else       { if (v >= va || v >= vb || v >= vc) return 0; }
        }
    }
    return 1;
}

/* 主方向: 梯度方向直方图 36 bin, 取主峰 */
static double dominant_angle(const uint8_t *im, int w, int h, int x, int y, double radius) {
    int bins = 36;
    double hist[36] = {0};
    int R = (int)radius; if (R < 3) R = 3;
    double sig = radius * 0.5;
    double wsum = 0;
    for (int dy = -R; dy <= R; dy++) {
        for (int dx = -R; dx <= R; dx++) {
            int xx = x + dx, yy = y + dy;
            if (xx < 1 || yy < 1 || xx >= w-1 || yy >= h-1) continue;
            double gx = im[yy*w + xx+1] - im[yy*w + xx-1];
            double gy = im[(yy+1)*w + xx] - im[(yy-1)*w + xx];
            double mag = sqrt((double)gx*gx + gy*gy);
            if (mag < 1e-6) continue;
            double wt = mag * exp(-(dx*dx + dy*dy) / (2*sig*sig));
            double ang = atan2(gy, gx);
            int b = (int)((ang + PI) / (2*PI) * bins) % bins;
            if (b < 0) b += bins;
            hist[b] += wt; wsum += wt;
        }
    }
    if (wsum < 1e-9) return 0;
    /* 平滑直方图 */
    double sm[36];
    for (int i = 0; i < bins; i++)
        sm[i] = (hist[(i-1+bins)%bins] + hist[i] + hist[(i+1)%bins]) / 3.0;
    int best = 0;
    for (int i = 1; i < bins; i++) if (sm[i] > sm[best]) best = i;
    return ((best + 0.5) * (2*PI) / bins) - PI;
}

/* 128 维描述子: 4x4 网格 x 8 方向, 相对主方向旋转 */
static void compute_desc(const uint8_t *im, int w, int h, int x, int y, double angle, float *desc) {
    memset(desc, 0, 128 * sizeof(float));
    int R = 11; /* 16x16 区域的一半稍放宽 */
    double ca = cos(angle), sa = sin(angle);
    double hist[4][4][8]; memset(hist, 0, sizeof(hist));
    for (int dy = -R; dy <= R; dy++) {
        for (int dx = -R; dx <= R; dx++) {
            /* 旋转采样坐标到主方向对齐 */
            int rx = (int)( dx*ca + dy*sa);
            int ry = (int)(-dx*sa + dy*ca);
            int xx = x + rx, yy = y + ry;
            if (xx < 1 || yy < 1 || xx >= w-1 || yy >= h-1) continue;
            double gx = im[yy*w + xx+1] - im[yy*w + xx-1];
            double gy = im[(yy+1)*w + xx] - im[(yy-1)*w + xx];
            double mag = sqrt((double)gx*gx + gy*gy);
            if (mag < 1e-6) continue;
            double a = atan2(gy, gx) - angle;
            while (a < 0) a += 2*PI; while (a >= 2*PI) a -= 2*PI;
            /* 网格位置 */
            int gx_i = (int)((rx + 8) / 4.0), gy_i = (int)((ry + 8) / 4.0);
            if (gx_i < 0) gx_i = 0; if (gx_i > 3) gx_i = 3;
            if (gy_i < 0) gy_i = 0; if (gy_i > 3) gy_i = 3;
            int ob = (int)(a / (2*PI) * 8) % 8;
            double gw = exp(-(dx*dx + dy*dy) / (2.0 * 64.0));
            hist[gy_i][gx_i][ob] += (float)(mag * gw);
        }
    }
    for (int i = 0; i < 128; i++) desc[i] = 0;
    int idx = 0;
    for (int gy = 0; gy < 4; gy++)
        for (int gx = 0; gx < 4; gx++)
            for (int o = 0; o < 8; o++)
                desc[idx++] = (float)hist[gy][gx][o];
    /* L2 归一化 + 截断 0.2 + 再归一化 */
    double norm = 0;
    for (int i = 0; i < 128; i++) norm += desc[i]*desc[i];
    norm = sqrt(norm);
    if (norm < 1e-9) return;
    for (int i = 0; i < 128; i++) { desc[i] /= (float)norm; if (desc[i] > 0.2f) desc[i] = 0.2f; }
    norm = 0;
    for (int i = 0; i < 128; i++) norm += desc[i]*desc[i];
    norm = sqrt(norm);
    if (norm > 1e-9) for (int i = 0; i < 128; i++) desc[i] /= (float)norm;
}

/* Shi-Tomasi 角点检测 (指纹脊线端点/分歧点即细节点), 多尺度取点 */
/* 浮点图主方向 */
static double dominant_angle_f(const double *im, int w, int h, int x, int y, double radius) {
    int bins=36; double hist[36]={0}; int R=(int)radius; if(R<3)R=3;
    double sig=radius*0.5;
    for(int dy=-R;dy<=R;dy++)for(int dx=-R;dx<=R;dx++){
        int xx=x+dx, yy=y+dy;
        if(xx<1||yy<1||xx>=w-1||yy>=h-1) continue;
        double gx=im[yy*w+xx+1]-im[yy*w+xx-1];
        double gy=im[(yy+1)*w+xx]-im[(yy-1)*w+xx];
        double mag=sqrt(gx*gx+gy*gy); if(mag<1e-6) continue;
        double wt=mag*exp(-(dx*dx+dy*dy)/(2*sig*sig));
        double ang=atan2(gy,gx);
        int b=(int)((ang+PI)/(2*PI)*bins)%bins; if(b<0)b+=bins;
        hist[b]+=wt;
    }
    double sm[36]; for(int i=0;i<bins;i++) sm[i]=(hist[(i-1+bins)%bins]+hist[i]+hist[(i+1)%bins])/3.0;
    int best=0; for(int i=1;i<bins;i++) if(sm[i]>sm[best]) best=i;
    return ((best+0.5)*(2*PI)/bins)-PI;
}

/* 浮点图 128 维描述子 */
static void compute_desc_f(const double *im, int w, int h, int x, int y, double angle, float *desc) {
    memset(desc,0,128*sizeof(float));
    int R=11; double ca=cos(angle), sa=sin(angle);
    double hist[4][4][8]; memset(hist,0,sizeof(hist));
    for(int dy=-R;dy<=R;dy++)for(int dx=-R;dx<=R;dx++){
        int rx=(int)(dx*ca+dy*sa), ry=(int)(-dx*sa+dy*ca);
        int xx=x+rx, yy=y+ry;
        if(xx<1||yy<1||xx>=w-1||yy>=h-1) continue;
        double gx=im[yy*w+xx+1]-im[yy*w+xx-1];
        double gy=im[(yy+1)*w+xx]-im[(yy-1)*w+xx];
        double mag=sqrt(gx*gx+gy*gy); if(mag<1e-6) continue;
        double a=atan2(gy,gx)-angle; while(a<0)a+=2*PI; while(a>=2*PI)a-=2*PI;
        int gi=(int)((rx+8)/4.0), gj=(int)((ry+8)/4.0);
        if(gi<0)gi=0; if(gi>3)gi=3; if(gj<0)gj=0; if(gj>3)gj=3;
        int ob=(int)(a/(2*PI)*8)%8;
        double gw=exp(-(dx*dx+dy*dy)/128.0);
        hist[gj][gi][ob]+=mag*gw;
    }
    int idx=0; for(int gj=0;gj<4;gj++)for(int gi=0;gi<4;gi++)for(int o=0;o<8;o++) desc[idx++]=(float)hist[gj][gi][o];
    double norm=0; for(int i=0;i<128;i++) norm+=desc[i]*desc[i]; norm=sqrt(norm);
    if(norm<1e-9) return;
    for(int i=0;i<128;i++){ desc[i]/=(float)norm; if(desc[i]>0.2f)desc[i]=0.2f; }
    norm=0; for(int i=0;i<128;i++) norm+=desc[i]*desc[i]; norm=sqrt(norm);
    if(norm>1e-9) for(int i=0;i<128;i++) desc[i]/=(float)norm;
}

int extract_features(const Image *img, Features *f) {
    f->n = 0; f->k = (Keypoint *)malloc(sizeof(Keypoint) * MAX_FEAT);
    if (!f->k) return -1;

    /* 在 3 个尺度上检测角点: 原图 + 高斯平滑, 增强尺度鲁棒性 */
    Image levels[1];
    levels[0] = *img;
    int nlevels = 1;
    double scales[1] = {1.0};
    /* 非极大值抑制半径 */
    int NMS = 5;
    /* 用响应图做 NMS */
    size_t npix = (size_t)img->w * img->h;
    double *resp = (double*)calloc(npix, sizeof(double));

    for (int lv = 0; lv < nlevels && f->n < MAX_FEAT; lv++) {
        Image *im = &levels[lv];
        int w = im->w, h = im->h;
        double lambda_min_th = 40.0 * scales[lv];  /* Shi-Tomasi 阈值 */
        /* 计算每个像素的角点响应 (结构矩阵较小特征值) */
        for (int y = 3; y < h-3 && f->n < MAX_FEAT; y++) {
            for (int x = 3; x < w-3 && f->n < MAX_FEAT; x++) {
                double Ixx=0, Iyy=0, Ixy=0;
                for (int dy=-2; dy<=2; dy++) for (int dx=-2; dx<=2; dx++) {
                    int xx=x+dx, yy=y+dy;
                    int gx = (int)im->p[yy*w+xx+1] - (int)im->p[yy*w+xx-1];
                    int gy = (int)im->p[(yy+1)*w+xx] - (int)im->p[(yy-1)*w+xx];
                    double wgt = exp(-(dx*dx+dy*dy)/8.0);
                    Ixx += gx*gx*wgt; Iyy += gy*gy*wgt; Ixy += gx*gy*wgt;
                }
                double tr = Ixx+Iyy;
                double det = Ixx*Iyy - Ixy*Ixy;
                if (det < 0) continue;
                /* 较小特征值 = (tr - sqrt(tr^2-4det))/2 */
                double disc = tr*tr - 4*det; if (disc < 0) continue;
                double lmin = (tr - sqrt(disc))/2.0;
                if (lmin < lambda_min_th) continue;
                resp[y*w+x] = lmin;
            }
        }
        /* NMS: 找局部最大响应 */
        for (int y = 3; y < h-3 && f->n < MAX_FEAT; y++) {
            for (int x = 3; x < w-3 && f->n < MAX_FEAT; x++) {
                double v = resp[y*w+x];
                if (v < lambda_min_th) continue;
                int ismax = 1;
                for (int dy=-NMS; dy<=NMS && ismax; dy++) for (int dx=-NMS; dx<=NMS; dx++) {
                    if (dx==0 && dy==0) continue;
                    int yy=y+dy, xx=x+dx;
                    if (yy<0||xx<0||yy>=h||xx>=w) continue;
                    if (resp[yy*w+xx] > v) { ismax=0; break; }
                }
                if (!ismax) continue;
                /* 跨尺度去重: 检查已有点 */
                int dup=0;
                for (int i=0;i<f->n;i++) {
                    double dx=f->k[i].x-x, dy=f->k[i].y-y;
                    if (dx*dx+dy*dy < NMS*NMS) { dup=1; break; }
                }
                if (dup) continue;

                double radius = 8.0 * scales[lv];
                /* 主方向: 在对应尺度图上 */
                double ang = dominant_angle(img->p, img->w, img->h, x, y, radius);
                Keypoint *kp = &f->k[f->n];
                kp->x = x; kp->y = y;
                kp->sigma = scales[lv];
                kp->angle = ang;
                compute_desc(img->p, img->w, img->h, x, y, ang, kp->desc);
                /* 过滤掉全零描述子 */
                double ns=0; for(int i=0;i<128;i++) ns+=kp->desc[i]*kp->desc[i];
                if (ns < 1e-6) continue;
                f->n++;
                if (f->n >= MAX_FEAT) break;
            }
        }
        memset(resp, 0, npix*sizeof(double));
    }

    free(resp);

    if (f->n < MIN_FEAT) { free(f->k); f->k=NULL; f->n=0; return -1; }
    Keypoint *shrunk = (Keypoint*)realloc(f->k, sizeof(Keypoint)*f->n);
    if (shrunk) f->k = shrunk;
    return f->n;
}

void features_free(Features *f) { free(f->k); f->k = NULL; f->n = 0; }

/* ---------- 匹配 ---------- */
typedef struct { int ai, bi; } Pair;

static double desc_dist(const float *a, const float *b) {
    double s = 0;
    for (int i = 0; i < 128; i++) { double d = a[i]-b[i]; s += d*d; }
    return sqrt(s);
}

/* 单方向 ratio test + RANSAC, 返回内点数 */
static int match_one_way(const Features *a, const Features *b, Pair **out_pairs, int *out_n, double px_th) {
    Pair *pairs = (Pair *)malloc(sizeof(Pair) * (a->n + 1));
    int np = 0;
    for (int i = 0; i < a->n; i++) {
        double d1 = 1e9, d2 = 1e9; int j1 = -1;
        for (int j = 0; j < b->n; j++) {
            double d = desc_dist(a->k[i].desc, b->k[j].desc);
            if (d < d1) { d2 = d1; d1 = d; j1 = j; }
            else if (d < d2) { d2 = d; }
        }
        if (j1 >= 0 && d1 < RATIO_TEST * d2) { pairs[np].ai = i; pairs[np].bi = j1; np++; }
    }
    *out_pairs = pairs; *out_n = np;
    if (np < 3) return 0;

    /* RANSAC: 相似变换 x' = s*R(x) + t, 复数表示 w = A*z + B */
    int best = 0;
    int tries = 2000;
    srand(12345);
    /* 确定性候选: 位移直方图投票, 找最常见的 (dx,dy) 作为纯平移假设 */
    {
        int bx=0, by=0, bestvote=0;
        for (int i=0;i<np;i++) {
            double vxi = b->k[pairs[i].bi].x - a->k[pairs[i].ai].x;
            double vyi = b->k[pairs[i].bi].y - a->k[pairs[i].ai].y;
            int vote=0;
            for (int j=0;j<np;j++) {
                double vxj = b->k[pairs[j].bi].x - a->k[pairs[j].ai].x;
                double vyj = b->k[pairs[j].bi].y - a->k[pairs[j].ai].y;
                if (fabs(vxi-vxj)<2.0 && fabs(vyi-vyj)<2.0) vote++;
            }
            if (vote>bestvote) { bestvote=vote; bx=(int)vxi; by=(int)vyi; }
        }
        if (bestvote>0) {
            int inl=0;
            for (int k=0;k<np;k++) {
                double dx=b->k[pairs[k].bi].x-a->k[pairs[k].ai].x-bx;
                double dy=b->k[pairs[k].bi].y-a->k[pairs[k].ai].y-by;
                if (dx*dx+dy*dy<px_th*px_th) inl++;
            }
            if (inl>best) best=inl;
        }
    }
    for (int it = 0; it < tries; it++) {
        int i1 = rand() % np, i2 = rand() % np;
        if (i1 == i2) continue;
        double zx1 = a->k[pairs[i1].ai].x, zy1 = a->k[pairs[i1].ai].y;
        double zx2 = a->k[pairs[i2].ai].x, zy2 = a->k[pairs[i2].ai].y;
        double wx1 = b->k[pairs[i1].bi].x, wy1 = b->k[pairs[i1].bi].y;
        double wx2 = b->k[pairs[i2].bi].x, wy2 = b->k[pairs[i2].bi].y;
        double den = (zx1-zx2)*(zx1-zx2) + (zy1-zy2)*(zy1-zy2);
        if (den < 1e-6) continue;
        /* A = (w1-w2)/(z1-z2) 复数除法 */
        double nr = (wx1-wx2)*(zx1-zx2) + (wy1-wy2)*(zy1-zy2);
        double ni = (wy1-wy2)*(zx1-zx2) - (wx1-wx2)*(zy1-zy2);
        double ar = nr/den, ai = ni/den;
        /* B = w1 - A*z1 */
        double br = wx1 - (ar*zx1 - ai*zy1);
        double bi = wy1 - (ar*zy1 + ai*zx1);

        int inliers = 0;
        for (int k = 0; k < np; k++) {
            double x = a->k[pairs[k].ai].x, y = a->k[pairs[k].ai].y;
            double px = ar*x - ai*y + br, py = ar*y + ai*x + bi;
            double dx = px - b->k[pairs[k].bi].x, dy = py - b->k[pairs[k].bi].y;
            if (dx*dx + dy*dy < px_th*px_th) inliers++;
        }
        if (inliers > best) best = inliers;
    }
    return best;
}

int match_features(const Features *a, const Features *b) {
    if (a->n < MIN_FEAT || b->n < MIN_FEAT) return 0;
    Pair *pa = NULL, *pb = NULL; int na = 0, nb = 0;
    int sa = match_one_way(a, b, &pa, &na, 3.0);
    int sb = match_one_way(b, a, &pb, &nb, 3.0);
    free(pa); free(pb);
    return sa < sb ? sa : sb;
}

/* ---------- 模板存取 ---------- */
#define TPL_MAGIC 0x45474953u /* "EGIS" */
#define TPL_VER 1

int save_template(const char *path, const Features *f) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    uint32_t magic = TPL_MAGIC, ver = TPL_VER, n = (uint32_t)f->n;
    fwrite(&magic, 4, 1, fp); fwrite(&ver, 4, 1, fp); fwrite(&n, 4, 1, fp);
    for (int i = 0; i < f->n; i++) {
        Keypoint *k = &f->k[i];
        fwrite(&k->x, 8, 1, fp); fwrite(&k->y, 8, 1, fp);
        fwrite(&k->sigma, 8, 1, fp); fwrite(&k->angle, 8, 1, fp);
        fwrite(k->desc, 4, 128, fp);
    }
    fclose(fp); return 0;
}

int load_template(const char *path, Features *f) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    uint32_t magic, ver, n;
    if (fread(&magic, 4, 1, fp) != 1 || magic != TPL_MAGIC ||
        fread(&ver, 4, 1, fp) != 1 || ver != TPL_VER ||
        fread(&n, 4, 1, fp) != 1 || n > FP_MAX_KP) { fclose(fp); return -1; }
    f->n = (int)n; f->k = (Keypoint *)malloc(sizeof(Keypoint) * f->n);
    if (!f->k) { fclose(fp); return -1; }
    for (int i = 0; i < f->n; i++) {
        Keypoint *k = &f->k[i];
        fread(&k->x, 8, 1, fp); fread(&k->y, 8, 1, fp);
        fread(&k->sigma, 8, 1, fp); fread(&k->angle, 8, 1, fp);
        fread(k->desc, 4, 128, fp);
    }
    fclose(fp); return 0;
}


/* 调试: 指定 RANSAC 像素阈值, 返回双向最小内点数 */
int debug_match(const Features *a, const Features *b, double px) {
    if (a->n < MIN_FEAT || b->n < MIN_FEAT) return 0;
    Pair *pa=NULL,*pb=NULL; int na=0,nb=0;
    int sa=match_one_way(a,b,&pa,&na,px);
    int sb=match_one_way(b,a,&pb,&nb,px);
    free(pa); free(pb);
    return sa<sb?sa:sb;
}


/* 平移搜索归一化互相关: 对小图/按压位置固定的指纹很有效 */
double match_ncc(const Image *a, const Image *b, int max_shift, int *best_dx, int *best_dy) {
    if (a->w != b->w || a->h != b->h) return -1;
    int w = a->w, h = a->h;
    /* 内缩区域, 避免平移越界 */
    int m = max_shift;
    int x0 = m, x1 = w - m, y0 = m, y1 = h - m;
    double best = -2; int bdx=0, bdy=0;
    for (int dy = -m; dy <= m; dy++) {
        for (int dx = -m; dx <= m; dx++) {
            double sa=0, sb=0, saa=0, sbb=0, sab=0; int n=0;
            for (int y = y0; y < y1; y += 2) {
                for (int x = x0; x < x1; x += 2) {
                    double va = a->p[y*w + x];
                    double vb = b->p[(y+dy)*w + (x+dx)];
                    sa+=va; sb+=vb; saa+=va*va; sbb+=vb*vb; sab+=va*vb; n++;
                }
            }
            double num = sab - sa*sb/n;
            double den = sqrt((saa-sa*sa/n)*(sbb-sb*sb/n));
            if (den < 1e-6) continue;
            double r = num/den;
            if (r > best) { best=r; bdx=dx; bdy=dy; }
        }
    }
    if (best_dx) *best_dx = bdx;
    if (best_dy) *best_dy = bdy;
    return best;
}
