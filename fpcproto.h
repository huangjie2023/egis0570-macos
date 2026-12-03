/*
 * fpcproto.h - fpcd 守护进程协议与公共常量
 * Unix socket: /var/run/fpcd.sock (root:wheel 660)
 * 逐行 UTF-8 文本请求/应答
 */
#ifndef FPCPROTO_H
#define FPCPROTO_H

#define FPC_SOCK        "/var/run/fpcd.sock"
#define FPC_STORE       "/private/var/db/egis0570/store"
#define FPC_TPL_DIR     "/private/var/db/egis0570/store/tpl"
#define FPC_STAGE_DIR   "/tmp/.fpc-enroll"
#define FPC_PAUSE_FILE  "/tmp/.fpc.pause"
#define FPC_PID_FILE    "/var/run/fpcd.pid"

#define FPC_DEFAULT_TIMEOUT   10      /* AUTH 默认等待秒数 */
#define FPC_TOKEN_LIFETIME    15      /* 令牌有效秒数 */
#define FPC_MATCH_THRESHOLD   0.50    /* 综合得分阈值；实测标定 2026-12-03：同指min=0.602 异指max=0.373 */
#define FPC_MIN_FEATURES      6       /* 采集帧最少特征数 */
#define FPC_COOLDOWN          2       /* 同一手指签令牌后的冷却秒数 */

#define FPC_MAX_FINGER        10
#define FPC_MAX_PER_FINGER    8
#define FPC_MAX_TPL           56

#endif
