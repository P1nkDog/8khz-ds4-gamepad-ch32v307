/********************************** (C) COPYRIGHT  *******************************
* File Name          : joystick.c
* Author             : P1nkDog
* Version            : V1.0.0
* Date               : 2026/07/10
* Description        : 摇杆ADC数据处理：硬件取反、死区、死区外满量程映射、校准状态机
*********************************************************************************/

#include "joystick.h"
#include "config.h"
#include "input.h"
#include "us_timer.h"
#include <string.h>

//--------------------------------------------------------------------+
// 常量与轴编号
//--------------------------------------------------------------------+

#define JOYSTICK_OUTPUT_MID 2048
#define JOYSTICK_OUTPUT_MAX 4095
#define JOYSTICK_DEADZONE_MAX 2047U

//死区上限必须与 Config/config.h 的 CONFIG_DEADZONE_MAX 严格一致：
//  JOYSTICK_DEADZONE_MAX 是 joystick_map_axis() 的运行时钳位上限，
//  CONFIG_DEADZONE_MAX   是 config_validate() 的写入前拒绝上限。
//  两个宏一旦分叉，就会出现"校验放行的死区计数被运行层静默钳位"，
//  或者反向"合法值被拒收"，都属于难以排查的隐性不一致，所以在编译期直接绑定。
_Static_assert(CONFIG_DEADZONE_MAX == JOYSTICK_DEADZONE_MAX,
               "deadzone upper bound mismatch between config.h and joystick.c");

//轴编号
enum{
    AXIS_LX = 0,
    AXIS_LY = 1,
    AXIS_RX = 2,
    AXIS_RY = 3,
};


//--------------------------------------------------------------------+
// 校准状态机
//--------------------------------------------------------------------+

//校准状态流转（严格单向，任何越阶调用都被忽略）：
//
//   CALIB_IDLE ──start──▶ CALIB_START ──sample──▶ CALIB_CENTER_SAMPLED
//        ▲                    │                        │
//        │                    │ cancel                 │ track_start
//        │                    ▼                        ▼
//        └────── cancel/回滚 ─────────────────── CALIB_TRACKING ──end──▶ CALIB_IDLE
//
// 只有 CALIB_TRACKING 才允许写 Flash；其余状态中断一律回到 IDLE + 快照回滚。
typedef enum{
    CALIB_IDLE = 0,          //未校准
    CALIB_START,             //已进入校准（快照已备份，等待采样中心）
    CALIB_CENTER_SAMPLED,    //中心已采样（允许重采，等待开始跟踪）
    CALIB_TRACKING,          //正在跟踪各轴极值
} CalibState;

//单侧有效行程下限（ADC count）
//  track_end 判"是否推到位"用：只判 min<center<max 挡不住噪声——静止时也要有
//  几个 count 的抖动，那样噪声就能"校准"成功并把行程放大成满量程。
//  200 count 约占 12bit 全量程的 4.9%，远低于真实摇杆的机械行程，不会误杀正常校准。
#define CALIB_MIN_SPAN 200


//--------------------------------------------------------------------+
// 静态变量
//--------------------------------------------------------------------+

typedef struct{
    uint16_t min;
    uint16_t center;
    uint16_t max;
    uint16_t dz;
    int32_t  denom_neg;
    int32_t  denom_pos;
    uint32_t scale_neg_q16;
    uint32_t scale_pos_q16;
    bool     valid;
} AxisScaleCache;

static CalibState calib_state;
static JoystickOutput joy_out;
static uint16_t raw_logical[4]; //4轴逻辑原始值（取反后）
static uint16_t track_min[4];
static uint16_t track_center[4];
static uint16_t track_max[4];
static JoystickCalibConfig calib_backup; //校准前快照，用于 cancel/失败回滚
static AxisScaleCache axis_cache[4];     //各轴 Q16 倒数乘法缓存（消除热路径除法）


//--------------------------------------------------------------------+
// 内部函数
//--------------------------------------------------------------------+

//读取一个轴的逻辑原始值（取反后）
static uint16_t joystick_read_axis(uint8_t axis, const JoystickData *raw){
    uint16_t v;
    switch(axis){
        case AXIS_LX: v = raw->lx; break;
        case AXIS_LY: v = raw->ly; break;
        case AXIS_RX: v = raw->rx; break;
        case AXIS_RY: v = raw->ry; break;
        default: v = 0; break;
    }
    //硬件方向取反
    if (axis == AXIS_LX || axis == AXIS_RX) {
        v = JOYSTICK_OUTPUT_MAX - v;
    }
    return v;
}

//单轴死区外满量程映射（12-bit 计数死区：deadzone_counts 即死区半径，单位 ADC count）
//  invert = 后置软件反转：只翻最终映射结果，不参与 raw/标定的坐标系，
//  因此切换反转不会影响已标定的 min/center/max，也无需重新校准。
//  热路径优化：按轴缓存 Q16 倒数缩放因子，仅在标定/死区变更时重算除法，稳态零除法。
static uint16_t joystick_map_axis(uint8_t axis, uint16_t raw, const JoystickCalibration *calib, uint16_t deadzone_counts, bool invert){
    if(deadzone_counts > JOYSTICK_DEADZONE_MAX) deadzone_counts = JOYSTICK_DEADZONE_MAX;

    AxisScaleCache *c = &axis_cache[axis];
    if (!c->valid ||
        c->min != calib->min ||
        c->center != calib->center ||
        c->max != calib->max ||
        c->dz != deadzone_counts) {
        int32_t dn = (int32_t)calib->center - (int32_t)calib->min - (int32_t)deadzone_counts;
        int32_t dp = (int32_t)calib->max - (int32_t)calib->center - (int32_t)deadzone_counts;
        c->min           = calib->min;
        c->center        = calib->center;
        c->max           = calib->max;
        c->dz            = deadzone_counts;
        c->denom_neg     = dn;
        c->denom_pos     = dp;
        c->scale_neg_q16 = (dn > 0) ? (((uint32_t)JOYSTICK_OUTPUT_MID << 16) / (uint32_t)dn) : 0u;
        c->scale_pos_q16 = (dp > 0) ? (((uint32_t)(JOYSTICK_OUTPUT_MAX - JOYSTICK_OUTPUT_MID) << 16) / (uint32_t)dp) : 0u;
        c->valid         = true;
    }

    const int32_t center = (int32_t)c->center;
    const int32_t min    = (int32_t)c->min;
    const int32_t dz     = (int32_t)c->dz;
    const int32_t r      = (int32_t)raw;

    uint16_t out;

    if (r >= (center - dz) && r <= (center + dz)) {
        //死区内：静止零漂恒为正中
        out = JOYSTICK_OUTPUT_MID;
    } else if (r < (center - dz)) {
        //死区外负方向
        if (c->denom_neg <= 0) {
            out = JOYSTICK_OUTPUT_MID;
        } else if (r <= min) {
            out = 0u;
        } else {
            uint32_t v = ((uint32_t)(r - min) * c->scale_neg_q16) >> 16;
            if (v > (uint32_t)(JOYSTICK_OUTPUT_MID - 1)) v = (uint32_t)(JOYSTICK_OUTPUT_MID - 1);
            out = (uint16_t)v;
        }
    } else {
        //死区外正方向
        if (c->denom_pos <= 0) {
            out = JOYSTICK_OUTPUT_MID;
        } else {
            int32_t delta = r - center - dz;
            if (delta >= c->denom_pos) {
                out = JOYSTICK_OUTPUT_MAX;
            } else {
                uint32_t t = ((uint32_t)delta * c->scale_pos_q16) >> 16;
                if (t > (uint32_t)(JOYSTICK_OUTPUT_MAX - JOYSTICK_OUTPUT_MID)) {
                    t = (uint32_t)(JOYSTICK_OUTPUT_MAX - JOYSTICK_OUTPUT_MID);
                }
                out = (uint16_t)(JOYSTICK_OUTPUT_MID + t);
            }
        }
    }

    //后置反转：中点(2048)保持不动，确保死区内静止零漂严格居中
    if (invert && out != JOYSTICK_OUTPUT_MID) {
        out = (uint16_t)(JOYSTICK_OUTPUT_MAX - out);
    }

    return out;
}

//--------------------------------------------------------------------+
// 校准接口
//--------------------------------------------------------------------+

//进入校准模式
//  只有从 IDLE 进入时才抓快照：连续两次 start 不会用"半成品"覆盖掉原始有效备份。
//  返回值：true = 已进入 CALIB_START；false = 状态不符或配置不可用（调用方据此回报错误）。
bool joystick_calib_start(void){
    if (calib_state != CALIB_IDLE) return false;

    const JoystickCalibConfig *cur =
        (const JoystickCalibConfig *)config_get(CONFIG_ID_JOYSTICK_CALIB);
    if (cur == NULL) return false;

    memcpy(&calib_backup, cur, sizeof(calib_backup));
    calib_state = CALIB_START;
    return true;
}

//采样中心值（16 帧平均）
//  只接受 CALIB_START / CALIB_CENTER_SAMPLED（后者 = 重采中心）；其余状态直接忽略。
//  返回值：true = 已写入新中心；false = 状态不符或配置不可用。
bool joystick_calib_sample_center(void){
    if (calib_state != CALIB_START && calib_state != CALIB_CENTER_SAMPLED) return false;

    JoystickData raw;
    uint32_t sum[4] = {0, 0, 0, 0};
    const uint8_t N = 16;

    //同步单次触发采 16 帧求平均：每次间隔约 25us（合计约 0.47ms），
    //既保证 16 份独立新样本，又避免背靠背采在同一瞬间纹波相位上。
    for(uint8_t i = 0; i < N; i++){
        input_trigger_joystick();
        input_read_joystick(&raw);
        for(uint8_t a = 0; a < 4; a++){
            sum[a] += joystick_read_axis(a, &raw);
        }
        uint32_t t0 = micros();
        while ((uint32_t)(micros() - t0) < 25u) {
        }
    }

    for(uint8_t a = 0; a < 4; a++){
        track_center[a] = (uint16_t)(sum[a] / N);
    }
    //刻意不改写活动配置 g_joystickCalib：校准全程半成品只停留在纯 RAM 暂存变量里，
    //防止中途触发全局保存（如 0x1D 切配置或 0x12 保存）把未确认的 center 写进 Flash，
    //或因新 center 越出旧 [min, max] 导致全局层保存校验失败。
    calib_state = CALIB_CENTER_SAMPLED;
    return true;
}

//开始跟踪最大最小值
//  必须先完成中心采样，否则 min/max 没有基准——直接忽略，防止越阶调用把
//  "未标定"的极值当成有效行程。
//  返回值：true = 已进入 CALIB_TRACKING；false = 状态不符。
bool joystick_calib_track_start(void){
    if (calib_state != CALIB_CENTER_SAMPLED) return false;

    for (uint8_t a = 0; a < 4; a++) {
        uint16_t c = track_center[a];
        track_min[a] = c;
        track_max[a] = c;
        //活动配置在校准全程都保持"上一次合法校准"，半成品只存在于
        //track_min/track_center/track_max 这三个纯 RAM 变量里。
    }
    calib_state = CALIB_TRACKING;
    return true;
}

//跟踪阶段单轴极值更新（只由 joystick_process 每帧调用）
static void joystick_calib_update(uint8_t axis, uint16_t v){
    if (calib_state != CALIB_TRACKING) return;
    if (axis >= 4) return;

    if (v < track_min[axis]) track_min[axis] = v;
    if (v > track_max[axis]) track_max[axis] = v;
}

//结束跟踪
//  三道关：状态必须是 TRACKING、每侧行程都要够（CALIB_MIN_SPAN）、整组要通过
//  config_validate()。任一不过 → 不污染活动配置、回到 IDLE、返回 false，绝不落盘。
bool joystick_calib_track_end(void){
    if(calib_state != CALIB_TRACKING) return false;

    JoystickCalibConfig *calib = (JoystickCalibConfig *)config_get_mutable(CONFIG_ID_JOYSTICK_CALIB);
    if (calib == NULL) {
        calib_state = CALIB_IDLE;
        return false;
    }

    JoystickCalibConfig candidate;
    for(uint8_t a = 0; a < 4; a++){
        candidate.calib[a].min    = track_min[a];
        candidate.calib[a].center = track_center[a];
        candidate.calib[a].max    = track_max[a];
    }

    //行程检查：min < center < max 是基本结构，另加每侧最小跨度挡住"没推动"
    bool ok = true;
    for (uint8_t a = 0; a < 4; a++) {
        const JoystickCalibration *c = &candidate.calib[a];
        if (c->min >= c->center || c->center >= c->max) { ok = false; break; }
        if ((uint16_t)(c->center - c->min) < CALIB_MIN_SPAN) { ok = false; break; }
        if ((uint16_t)(c->max - c->center) < CALIB_MIN_SPAN) { ok = false; break; }
    }

    //最终合法性：走配置层统一的校验回调（min < center < max <= 4095）
    if (ok && !config_validate(CONFIG_ID_JOYSTICK_CALIB, &candidate)) {
        ok = false;
    }

    if (!ok) {
        memcpy(calib, &calib_backup, sizeof(calib_backup)); //防御性回滚
        calib_state = CALIB_IDLE;
        return false;
    }

    memcpy(calib, &candidate, sizeof(candidate));
    calib_state = CALIB_IDLE;
    config_mark_dirty(CONFIG_ID_JOYSTICK_CALIB);
    //落盘失败时 RAM 保留这份合法校准、dirty 仍为真，上位机可重发 CONFIG_SAVE 重试
    return config_save();
}

//取消校准
//  处于任意非 IDLE 状态都回滚到校准前快照并回到 IDLE。
//  返回值：true = 确实取消了校准；false = 本来就在 IDLE（无事可做，上位机可据此判错）。
bool joystick_calib_cancel(void){
    if (calib_state == CALIB_IDLE) return false;

    JoystickCalibConfig *calib = (JoystickCalibConfig *)config_get_mutable(CONFIG_ID_JOYSTICK_CALIB);
    if (calib != NULL) {
        memcpy(calib, &calib_backup, sizeof(calib_backup));
    }
    calib_state = CALIB_IDLE;
    return true;
}

bool joystick_calib_get_sampled_center(uint16_t out[4]){
    if (out == NULL) return false;
    if (calib_state != CALIB_CENTER_SAMPLED && calib_state != CALIB_TRACKING) return false;

    memcpy(out, track_center, sizeof(track_center));
    return true;
}

bool joystick_calib_is_active(void){
    return (calib_state != CALIB_IDLE);
}


//--------------------------------------------------------------------+
// 主处理
//--------------------------------------------------------------------+

//摇杆初始化
void joystick_init(void){
    calib_state = CALIB_IDLE;
    memset(&joy_out, 0, sizeof(joy_out));
    memset(axis_cache, 0, sizeof(axis_cache));
}

//摇杆进程
void joystick_process(void){
    JoystickData raw;
    //热路径直接读全局工作集（RAM 地址不变），省去每帧 2 次 config_get() 线性查表
    const JoystickCalibConfig *calib    = &g_joystickCalib;
    const GamepadSettings     *settings = &g_gamepadSettings;

    input_read_joystick(&raw);

    for (uint8_t a = 0; a < 4; a++) {
        uint16_t v = joystick_read_axis(a, &raw);
        raw_logical[a] = v;

        //校准跟踪：仅在 CALIB_TRACKING 下累积极值，其余状态是空操作
        joystick_calib_update(a, v);

        //死区外满量程映射
        uint16_t out;
        if (calib_state == CALIB_TRACKING || calib_state == CALIB_CENTER_SAMPLED) {
            out = JOYSTICK_OUTPUT_MID;
        } else {
            //左摇杆（LX/LY）用 deadzone_left，右摇杆（RX/RY）用 deadzone_right
            uint16_t dz = (a == AXIS_LX || a == AXIS_LY) ? settings->deadzone_left
                                                         : settings->deadzone_right;
            //轴向反转位：轴编号枚举 0=LX 1=LY 2=RX 3=RY 与掩码位序一一对应
            bool invert = (settings->invert_mask & (uint8_t)(1U << a)) != 0U;
            out = joystick_map_axis(a, v, &calib->calib[a], dz, invert);
        }
        switch (a) {
            case AXIS_LX: joy_out.lx = out; break;
            case AXIS_LY: joy_out.ly = out; break;
            case AXIS_RX: joy_out.rx = out; break;
            case AXIS_RY: joy_out.ry = out; break;
        }
    }
}

//获取映射后12bit输出
const JoystickOutput* joystick_get_output(void){
    return &joy_out;
}

//获取四轴原始值
const uint16_t* joystick_get_raw(void){
    return raw_logical;
}