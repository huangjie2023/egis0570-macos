/*
 * fpsift.h - 精简 SIFT 特征提取与匹配 (纯 C, 零第三方依赖)
 * 算法参考 libfprint-egis0570 (keno2003): SIFT + ratio test + RANSAC 双向匹配
 */
#ifndef FPSIFT_H
#define FPSIFT_H

#include <stdint.h>

#define FP_MAX_KP 2000

typedef struct { int w, h; uint8_t *p; } Image;

typedef struct {
    double x, y;        /* 预处理放大图中的坐标 */
    double sigma;       /* 尺度 */
    double angle;       /* 主方向, 弧度 */
    float  desc[128];   /* 归一化描述子 */
} Keypoint;

typedef struct { int n; Keypoint *k; } Features;

/* PGM (P2/P5) 读写 */
int  img_load(const char *path, Image *im);
int  img_save(const char *path, const Image *im);
void img_free(Image *im);

/* 预处理: 1-99 百分位对比度归一化 -> crop 3 像素边 -> 2x 双线性放大 */
int  preprocess(const Image *raw, Image *out);

/* 特征提取 */
int  extract_features(const Image *img, Features *f);
void features_free(Features *f);

/* 双向匹配, 返回 RANSAC 几何一致内点数 (两方向取较小值) */
int  match_features(const Features *a, const Features *b);

/* 平移搜索归一化互相关 (NCC), 返回最佳平移下的相关系数 [-1,1] */
double match_ncc(const Image *a, const Image *b, int max_shift, int *best_dx, int *best_dy);

/* 模板二进制存取 */
int  save_template(const char *path, const Features *f);
int  load_template(const char *path, Features *f);

#endif
