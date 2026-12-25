#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include "py/mphal.h"
//#include "irq.h"
#include "omv_boardconfig.h"
#include "omv_gpio.h"
#include "omv_i2c.h"
#include "omv_csi.h"
#include "ra8_capture.h"

// VIN callback diagnostics (ISR-safe: volatile globals, printed in main loop)
static volatile uint32_t g_vin_frame_complete = 0;
static volatile uint32_t g_vin_callback_count = 0;
static volatile uint32_t g_vin_last_tick = 0;
static volatile uint32_t g_vin_interval_ms = 0;

// VIN runtime mutable config (copied from FSP-generated const config at init)
capture_cfg_t OMV_VIN_CFG;
vin_extended_cfg_t OMV_VIN_CFG_EXTEND;

// 每像素字节数：GRAYSCALE(VIN 直接出 8bit Y)=1，其余(RGB565/YUV422)=2。
// frame_size、framebuffer 池大小、cache 失效长度全都必须用它，否则按 16bpp 去读
// 8bit 数据会得到"画面被复制/错位"。
static inline uint32_t ra_csi_bpp(pixformat_t p) {
    return (p == PIXFORMAT_GRAYSCALE) ? 1u : 2u;
}

// 把 VIN 的接收几何对齐到**传感器输出尺寸**（framesize 分辨率）。
// 必须在所有 R_VIN_Open() 之前调用：R_VIN_Open 会把这些字段直接写进寄存器
// (ra/fsp/src/r_vin/r_vin.c:92-96,125-127)，中间没有缓存，改 struct 即生效。
// ra_gen/common_data.c 与 configuration.xml 都不动 —— FSP 重新生成会覆盖它们，
// 而运行期覆盖已经够用（同一模式见 ports/ra8/mipi_csi_test.c 的 QVGA 试验）。
// 六个字段每次都全写，不做"值变了才写"的判断：这样 OMV_VIN_CFG_EXTEND 永远
// 不会相对 FSP 模板漂移，来回切 VGA/QVGA 也是幂等的。
//
// 注意这里读的是 csi->resolution[framesize] 而不是 csi->fb->u/v：fb->u/v 会被
// sensor.set_windowing() 改写成 ROI 尺寸，而本端口**没有**处理
// OMV_CSI_CONFIG_WINDOWING（见 ra_csi_config），VIN 从不参与 ROI 裁剪。
// 用 framesize 分辨率可保证 windowing 的行为与改动前逐字节一致。
static void omv_vin_apply_geometry(omv_csi_t *csi)
{
    uint16_t w = 640;
    uint16_t h = 480;

    // framesize 尚未设定时保持 FSP 生成的 VGA 基线。
    if (csi != NULL && csi->framesize >= OMV_CSI_FRAMESIZE_CUSTOM &&
        csi->framesize < OMV_CSI_FRAMESIZE_MAX) {
        uint16_t rw = csi->resolution[csi->framesize][0];
        uint16_t rh = csi->resolution[csi->framesize][1];
        if (rw > 0 && rh > 0) {
            w = rw;
            h = rh;
        }
    }

    OMV_VIN_CFG_EXTEND.input_ctrl.preclip.pixel_start = 0;
    OMV_VIN_CFG_EXTEND.input_ctrl.preclip.pixel_end   = w - 1;
    OMV_VIN_CFG_EXTEND.input_ctrl.preclip.line_start  = 0;
    OMV_VIN_CFG_EXTEND.input_ctrl.preclip.line_end    = h - 1;

    // 行距必须等于行像素数：ra_csi_snapshot 的 DMAC 是从 buffer 起始**连续**拷
    // fb->u*fb->v*2 字节，stride 留成 640 会拷出隔行交错的半幅数据。
    // 320/640 都是 16 的倍数，满足 16bpp 下 32 字节的写边界。
    OMV_VIN_CFG_EXTEND.input_ctrl.image_stride = w;

    OMV_VIN_CFG_EXTEND.conversion_data.uds_clipping_bits.cl_hsize = w;
    OMV_VIN_CFG_EXTEND.conversion_data.uds_clipping_bits.cl_vsize = h;
}

// 按 pixformat 设置 VIN 输出格式（与几何分开，重开时几何+格式各调一次）。
// 结构按 pixformat 分支，方便扩展。
//  · RGB565 : 默认 YCbCr->RGB，16bpp。写入值 == FSP 默认 -> 彩色通路逐字节不变。
//  · GRAY   : bypass 掉 YCbCr->RGB + YC 分离 + 只出 Y(8bit)。三者必须同时置。
// （YUV422 已移除：硬件透传顺序与 OpenMV 期望不一致且切换不稳定，暂不支持。）
static void omv_vin_apply_format(omv_csi_t *csi)
{
    pixformat_t pf = (csi != NULL) ? csi->pixformat : PIXFORMAT_RGB565;

    switch (pf) {
        case PIXFORMAT_GRAYSCALE:
            OMV_VIN_CFG_EXTEND.input_ctrl.cfg_bits.color_space_convert_bypass = 1;
            OMV_VIN_CFG_EXTEND.conversion_ctrl.data_mode_bits.data_conversion_mode = VIN_CONVERSION_MODE_YC_SEPARATED;
            OMV_VIN_CFG_EXTEND.conversion_ctrl.data_mode_bits.yc_transform_mode = VIN_YC_TRANSFORM_MODE_Y;
            OMV_VIN_CFG_EXTEND.conversion_ctrl.data_mode_bits.output_data_byte_swap = 1;
            break;

        case PIXFORMAT_RGB565:
        default:
            OMV_VIN_CFG_EXTEND.input_ctrl.cfg_bits.color_space_convert_bypass = 0;
            OMV_VIN_CFG_EXTEND.conversion_ctrl.data_mode_bits.data_conversion_mode = VIN_CONVERSION_MODE_NONE;
            OMV_VIN_CFG_EXTEND.conversion_ctrl.data_mode_bits.yc_transform_mode = VIN_YC_TRANSFORM_MODE_Y_CBCR;
            OMV_VIN_CFG_EXTEND.conversion_ctrl.data_mode_bits.output_data_byte_swap = 1;
            break;
    }
}

// 池环模式 VIN 需一次 CaptureStart 启动连续采集; 每次 R_VIN_Open 后需重新启动。
static bool s_vin_capture_started = false;

// 采集流水线开关 (对应 Titan ra8_capture_pipeline)。
// 关闭时 snapshot 返回前 abort, VIN 不在后台连续采集 —— 用于隔离图像算子基准测试。
static bool pipeline_enabled = true;

// ---- OMV-DIAG: 分段计时（诊断） --------------------------------------------
// 每次 ra_csi_snapshot 结束整体写一次，Python 侧 board.snap_us() 读【上一帧】。
// 只在临界路径上加了 4 次 mp_hal_ticks_us()（SysTick 读数），不影响数据通路。
// 回退：删除本块 + ra_csi_snapshot() 里所有 OMV-DIAG 标记行 + ra8_capture.h 的声明。
typedef struct {
    uint32_t wait;
    uint32_t copy;
    uint32_t inval;
    uint32_t preview;
    uint32_t total;
} omv_csi_snap_timing_t;

static volatile omv_csi_snap_timing_t g_snap_timing;

void ra8_csi_get_timing(uint32_t *out) {
    out[0] = g_snap_timing.wait;
    out[1] = g_snap_timing.copy;
    out[2] = g_snap_timing.inval;
    out[3] = g_snap_timing.preview;
    out[4] = g_snap_timing.total;
}

void ra8_vin_get_stats(uint32_t *out) {
    out[0] = g_vin_interval_ms;
    out[1] = g_vin_frame_complete;
    out[2] = g_vin_callback_count;
}

/* ============================================================================
 * VIN 池环零拷贝（Titan 式）
 * ============================================================================
 * VIN 的 MB1..MB3 指向 OpenMV framebuffer 主池里的 3 个缓冲（普通 cached
 * UMA/SDRAM），完成中断里把刚写完的那格换成 free 队列的新缓冲。这样：
 *   · 零拷贝：VIN 直接写最终图像，没有 DMAC 搬运；
 *   · CPU 读的是 cached 内存，预处理/JPEG 预览与“拷贝到 cached framebuffer”
 *     的旧实现同速；
 *   · Python 手里的帧永远不会被 VIN 覆盖（VIN 只拿 free 队列的缓冲）；
 *   · 一致性：claim 后 invalidate 一次；release 回 free 前由
 *     FB_FLAG_INVALIDATE 丢弃脚本绘制的脏行 —— 不需要 WT/clean/改 MPU。
 *
 * 池 5 帧：3 格挂在 VIN + 1 格 ready + 1 格 Python 手里。
 * 池缓冲的 data 只保证 32B 对齐（framebuffer_resize），VIN 要求 64B，
 * 所以每格实际交给 VIN 的地址是 align64(buffer->data)。
 *
 * 重写 omv_csi_snapshot()（上游是 __weak）：上游实现依赖 framebuffer 队列
 * 取上一帧做预览、把新帧推入 used、置 VB_FLAG_USED；这里接管同样的语义，
 * 并在下次调用前 release 上一帧缓冲。
 * -------------------------------------------------------------------------- */
/* ---- 池环零拷贝（Titan 式） --------------------------------------------- */
#define VIN_RING_BUFFERS   5u
#define VIN_RING_BANKS     3u
#define VIN_BUF_ALIGN      64u

static vbuffer_t * volatile s_ring_ready;     // 已完成、待任务领取（单槽）
static vbuffer_t * volatile s_ring_prev;      // 已交给 Python、待 release
static vbuffer_t *s_ring_banks[VIN_RING_BANKS];
static uint8_t   *s_ring_bank_data[VIN_RING_BANKS];
static framebuffer_t *s_ring_fb;
static size_t     s_ring_frame_bytes;
static volatile bool s_ring_fault;
static bool       s_ring_configured;
static bool       s_ring_vin_open;
static image_t    s_prev_image;
static bool       s_prev_image_valid;

static inline uint8_t *vin_ring_align(uint8_t *p) {
    return (uint8_t *) (((uintptr_t) p + (VIN_BUF_ALIGN - 1u)) &
                        ~(uintptr_t) (VIN_BUF_ALIGN - 1u));
}

/* VIN 关闭后调用：把挂载的 3 个缓冲还给 free 队列并清空环状态。 */
static void vin_ring_reset(bool return_banks) {
    if (return_banks && s_ring_fb && s_ring_fb->free_queue) {
        for (unsigned i = 0; i < VIN_RING_BANKS; i++) {
            if (s_ring_banks[i]) {
                framebuffer_reset(s_ring_banks[i]);
                queue_push(s_ring_fb->free_queue, s_ring_banks[i]);
            }
        }
    }
    for (unsigned i = 0; i < VIN_RING_BANKS; i++) {
        s_ring_banks[i] = NULL;
        s_ring_bank_data[i] = NULL;
    }
    s_ring_ready = NULL;
    s_ring_configured = false;
    s_ring_fault = false;
    s_prev_image_valid = false;
}

/* 关闭采集模块（abort / config 共用）：
 *   stop_sensor=true 时先让传感器停流——否则 VIN/MIPI 关闭后数据仍灌入接收端，
 *   重开后的头几帧是坏帧（偶发花屏/撕裂），对齐 Titan camera_close()。
 * 关闭 VIN 并把挂载的 3 个缓冲还回池、清环状态（s_ring_configured=false）。
 * 之后下一次 snapshot 会经 vin_ring_open() 完整重开（=“切换状态后重开模块”）。 */
static int vin_module_close(omv_csi_t *csi, bool stop_sensor) {
    if (stop_sensor && csi != NULL) {
        omv_i2c_write_reg(csi->i2c, csi->slv_addr, 0x4202, 2, 0x0F, 1);
    }
    s_vin_capture_started = false;
    if (s_ring_vin_open) {
        fsp_err_t err = R_VIN_Close(&g_cam_vin_ctrl);
        s_ring_vin_open = false;
        if (err != FSP_SUCCESS) {
            return -1;
        }
        vin_ring_reset(true);
    } else {
        vin_ring_reset(false);
    }
    s_prev_image_valid = false;
    return 0;
}

/* 任务线程：把 ready 帧取走并放进 used 队列（与 VIN 中断互斥）。 */
static vbuffer_t *vin_ring_claim(framebuffer_t *fb) {
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    vbuffer_t *buffer = (vbuffer_t *) s_ring_ready;
    if (buffer) {
        s_ring_ready = NULL;
        buffer->flags |= VB_FLAG_USED;
        queue_push(fb->used_queue, buffer);
    }
    __set_PRIMASK(primask);
    return buffer;
}

/* VIN 中断：把刚写完的格换成新缓冲，并发布完成帧。 */
static void vin_ring_isr_frame(uint32_t event_status, const uint8_t *p_buffer) {
    uint32_t status = R_VIN->MS;
    const uint32_t bank_mask = R_VIN_MS_FMS_Msk | R_VIN_MS_FBS_Msk;
    if (((status ^ event_status) & bank_mask) != 0) {
        return;     // 硬件状态已前进，这一帧的格位不可信
    }
    unsigned finished = (status & R_VIN_MS_FMS_Msk) >> R_VIN_MS_FMS_Pos;
    if (finished >= VIN_RING_BANKS) {
        return;
    }
    vbuffer_t *completed = s_ring_banks[finished];
    if (completed == NULL || p_buffer != s_ring_bank_data[finished]) {
        return;
    }

    // 优先复用尚未领取的 ready（旧帧直接丢弃），否则从 free 队列取。
    vbuffer_t *replacement = (vbuffer_t *) s_ring_ready;
    if (replacement) {
        s_ring_ready = NULL;
    } else if (s_ring_fb) {
        replacement = framebuffer_acquire(s_ring_fb, FB_FLAG_FREE);
    }
    if (replacement == NULL) {
        s_ring_fault = true;    // 无缓冲可换：保留旧格，这帧丢失
        return;
    }
    framebuffer_reset(replacement);
    uint8_t *data = vin_ring_align(replacement->data);
    if ((size_t) (data - replacement->data) + s_ring_frame_bytes > s_ring_fb->buf_size) {
        s_ring_fault = true;
        return;
    }
    for (unsigned i = 0; i < VIN_RING_BANKS; i++) {
        if (i != finished && s_ring_bank_data[i] == data) {
            s_ring_fault = true;
            return;
        }
    }

    volatile uint32_t *mailbox = (finished == 0) ? &R_VIN->MB1 :
                                 (finished == 1) ? &R_VIN->MB2 : &R_VIN->MB3;
    *mailbox = (uint32_t) (uintptr_t) data;
    s_ring_banks[finished] = replacement;
    s_ring_bank_data[finished] = data;
    __DSB();

    s_ring_ready = completed;
}

/* 完整重开采集模块（从 teardown 后调用）：
 *   1) 按当前 framesize 配 VIN 几何、按当前 pixformat 配 VIN 输出格式；
 *   2) 从池里取 3 个 bank 挂到 MB1..MB3（64B 对齐）；
 *   3) R_VIN_Open。
 * 成功后置 s_ring_configured=true，之后 snapshot 只需 CaptureStart。
 * 任何一步失败都 vin_ring_reset(true) 还池，保持状态一致（下次可再重试）。 */
static int vin_ring_open(omv_csi_t *csi, size_t frame_size) {
    framebuffer_t *fb = csi->fb;

    omv_vin_apply_geometry(csi);
    omv_vin_apply_format(csi);

    for (unsigned i = 0; i < VIN_RING_BANKS; i++) {
        vbuffer_t *b = framebuffer_acquire(fb, FB_FLAG_FREE);
        if (b == NULL) {
            vin_ring_reset(true);
            return OMV_CSI_ERROR_FRAMEBUFFER_ERROR;
        }
        framebuffer_reset(b);
        uint8_t *data = vin_ring_align(b->data);
        if ((size_t) (data - b->data) + frame_size > fb->buf_size) {
            queue_push(fb->free_queue, b);
            vin_ring_reset(true);
            return OMV_CSI_ERROR_FRAMEBUFFER_ERROR;
        }
        s_ring_banks[i] = b;
        s_ring_bank_data[i] = data;
        OMV_VIN_CFG_EXTEND.output_ctrl.image_buffer[i] = data;
    }
    OMV_VIN_CFG_EXTEND.output_ctrl.use_runtime_buffer = 0;
    s_ring_fb = fb;
    s_ring_frame_bytes = frame_size;
    s_ring_ready = NULL;
    s_ring_fault = false;
    if (R_VIN_Open(&g_cam_vin_ctrl, &OMV_VIN_CFG) != FSP_SUCCESS) {
        vin_ring_reset(true);
        return OMV_CSI_ERROR_CAPTURE_FAILED;
    }
    s_ring_vin_open = true;
    s_ring_configured = true;
    s_vin_capture_started = false;
    return 0;
}

int omv_csi_snapshot(omv_csi_t *csi, image_t *image, uint32_t flags) {
    if (!csi->snapshot) {
        return OMV_CSI_ERROR_CTL_UNSUPPORTED;
    }
    if (csi->pixformat == PIXFORMAT_INVALID) {
        return OMV_CSI_ERROR_INVALID_PIXFORMAT;
    }
    if (csi->framesize == OMV_CSI_FRAMESIZE_INVALID) {
        return OMV_CSI_ERROR_INVALID_FRAMESIZE;
    }
    // 尺寸检查放到 ra_csi_snapshot() 里：那里会在需要时把池扩到 ≥5 帧
    // （池还没分配时这里检查会误报 OVERFLOW）。

    // 预览上一帧：它还在 used 队列里，VIN 不会碰它
    if (s_prev_image_valid) {
        framebuffer_update_preview(&s_prev_image);
        s_prev_image_valid = false;
    }
    // 上一帧用完：还回 free 队列。INVALIDATE 丢弃脚本绘制的脏行，
    // 之后 VIN 才可能把它当作 DMA 目标。
    if (s_ring_prev) {
        framebuffer_release(csi->fb, FB_FLAG_USED | FB_FLAG_INVALIDATE);
        s_ring_prev = NULL;
    }

    #if defined(OMV_CSI_FSYNC_PIN)
    if (csi->frame_sync) {
        omv_gpio_write(OMV_CSI_FSYNC_PIN, 1);
    }
    #endif

    int ret = csi->snapshot(csi, image, flags);

    #if defined(OMV_CSI_FSYNC_PIN)
    if (csi->frame_sync) {
        omv_gpio_write(OMV_CSI_FSYNC_PIN, 0);
    }
    #endif

    if (ret >= 0 && csi->post_process && !(flags & OMV_CSI_FLAG_NO_POST)) {
        ret = csi->post_process(csi, image, flags);
    }

    if (ret >= 0) {
        s_prev_image = *image;
        s_prev_image_valid = true;
    }

    return ret;
}

bool ra8_capture_pipeline(int enable) {
    bool old = pipeline_enabled;
    if (enable >= 0) {
        pipeline_enabled = enable != 0;
    }
    return old;
}

//中断一次采集
static int ra_csi_abort(omv_csi_t *csi, bool fifo_flush, bool in_irq){
    (void) fifo_flush;
    (void) in_irq;
    // 停流 + 关 VIN + 还缓冲；下次 snapshot 经 vin_ring_open() 重开。
    return vin_module_close(csi, true);
}

//csi配置（pixformat/framesize/windowing 变更后由框架调用）
static int ra_csi_config(omv_csi_t *csi, omv_csi_config_t config){
    (void) config;
    // 配置延迟到第一次 snapshot（那时 framebuffer 池才按新 framesize/bpp 分配好）。
    // 这里只关 VIN + 还缓冲；改名/重配由下次 snapshot 的 vin_ring_open() 完成。
    return vin_module_close(csi, false);
}

static int ra_csi_shutdown(omv_csi_t *csi, int enable) {
    int ret = 0;
    if (enable) {
        ret = omv_csi_config(csi, OMV_CSI_CONFIG_DEINIT);
    } else {
        ret = omv_csi_config(csi, OMV_CSI_CONFIG_INIT);
    }
    return ret;
}

//获取一帧数据 - 轮询帧序列变化, 拷贝最新静态数组到 framebuffer
static int ra_csi_snapshot(omv_csi_t *csi, image_t *image, uint32_t flags){
    framebuffer_t *fb = csi->fb;
    const uint32_t t_begin = mp_hal_ticks_us();   // OMV-DIAG
    // 随 framesize 变化 (VGA 640x480x2 = 614400, QVGA 320x240x2 = 153600);
    // 由 omv_csi_set_framesize -> omv_csi_set_framebuffers 保证 buf_size >= 此值。
    // 两档都是 32 的倍数, 与下面按 cache line 做的失效范围一致。
    size_t frame_size = (size_t) fb->u * fb->v * ra_csi_bpp(csi->pixformat);

    // ---- 先保证池 ≥5 帧（尺寸变了就重建，重建前先关 VIN 还缓冲）------------
    if (fb->buf_count < VIN_RING_BUFFERS || fb->buf_size < frame_size + VIN_BUF_ALIGN) {
        if (s_ring_vin_open) {
            vin_module_close(csi, false);   // 池要重建：先关 VIN、还缓冲
        }
        if (framebuffer_resize(fb, VIN_RING_BUFFERS, frame_size + VIN_BUF_ALIGN) != 0) {
            return OMV_CSI_ERROR_FRAMEBUFFER_ERROR;
        }
        s_ring_configured = false;
        // 池被重建：旧指针全部作废
        s_prev_image_valid = false;
        s_ring_prev = NULL;
    }

    // ---- 需要时完整重开采集模块（几何+格式+挂 bank+Open）------------------
    if (!s_ring_configured) {
        int open_err = vin_ring_open(csi, frame_size);
        if (open_err != 0) {
            return open_err;
        }
    }

    // 首次 (或每次 Open 后) 需启动一次连续采集，VIN 自动轮转 buffer
    // 顺序对齐 Titan titan_camera_start(): CaptureStart → 5ms → 放行出流。
    // 不再重写 0x3008（唤醒位）—— 复位阶段已完成，重复写会让传感器重新上电，
    // 把 AEC/AWB 的收敛状态清掉。
    if (!s_vin_capture_started) {
        if (R_VIN_CaptureStart(&g_cam_vin_ctrl, NULL) != FSP_SUCCESS) {
            return OMV_CSI_ERROR_CAPTURE_FAILED;
        }
        mp_hal_delay_ms(5);
        omv_i2c_write_reg(csi->i2c, csi->slv_addr, 0x4202, 2, 0x00, 1);
        s_vin_capture_started = true;
    }

    const uint32_t t_wait0 = mp_hal_ticks_us();   // OMV-DIAG
    vbuffer_t *claimed = NULL;
    for (mp_uint_t start = mp_hal_ticks_ms(); ; mp_event_handle_nowait()) {
        claimed = vin_ring_claim(fb);
        if (claimed) {
            break;
        }
        if (s_ring_fault) {
            // 关掉 VIN、把挂载缓冲还回池；下次 snapshot 会重新配置
            csi->abort(csi, false, false);
            return OMV_CSI_ERROR_CAPTURE_FAILED;
        }
        if (flags & OMV_CSI_FLAG_NON_BLOCK) {
            return OMV_CSI_ERROR_WOULD_BLOCK;
        }
        if ((mp_hal_ticks_ms() - start) > OMV_CSI_TIMEOUT_MS) {
            return OMV_CSI_ERROR_CAPTURE_TIMEOUT;
        }
    }
    const uint32_t t_wait1 = mp_hal_ticks_us();   // OMV-DIAG

    // DMA 已写进 cached 缓冲：CPU 读取前让缓存里的旧行失效
    uint8_t *data = vin_ring_align(claimed->data);
    const uint32_t t_inv0 = mp_hal_ticks_us();    // OMV-DIAG
    SCB_InvalidateDCache_by_Addr((uint32_t *) data, (int32_t) frame_size);
    const uint32_t t_inv1 = mp_hal_ticks_us();    // OMV-DIAG

    s_ring_prev = claimed;    // 由 omv_csi_snapshot() 在下次调用前 release

    csi->fb->w = csi->transpose ? csi->fb->v : csi->fb->u;
    csi->fb->h = csi->transpose ? csi->fb->u : csi->fb->v;
    csi->fb->pixfmt = csi->pixformat;

    image->w = csi->fb->w;
    image->h = csi->fb->h;
    image->size = (uint32_t) frame_size;
    image->pixfmt = csi->pixformat;
    image->data = data;

    g_snap_timing.wait = t_wait1 - t_wait0;
    g_snap_timing.copy = 0;
    g_snap_timing.inval = t_inv1 - t_inv0;
    g_snap_timing.preview = 0;
    g_snap_timing.total = t_inv1 - t_begin;

    // 流水线关闭时本帧用完即停: VIN 回到未启动状态, 不占后台 DMA。
    // 下次 snapshot 会因 s_vin_capture_started=false 重新 CaptureStart。
    if (!pipeline_enabled && csi->abort(csi, false, false)) {
        return OMV_CSI_ERROR_CAPTURE_FAILED;
    }
    return 0;
}

int ra_csi_isp_reset(omv_csi_t *csi) {
    return 0;
}

//获取GPT定时器频率
static uint32_t ra_clk_get_frequency(omv_clk_t *clk){
    fsp_err_t err;
    timer_info_t p_info;
    err = R_GPT_InfoGet(&OMV_GPT_TIM_HANDLE, &p_info);
    if (err != FSP_SUCCESS) {
        return 0;
    }
    return p_info.clock_frequency / p_info.period_counts;
}

//设置GPT定时器频率
static int ra_clk_set_frequency(omv_clk_t *clk, uint32_t frequency){
    fsp_err_t err;
    timer_info_t p_info;
    err = R_GPT_InfoGet(&OMV_GPT_TIM_HANDLE, &p_info);
    if (err != FSP_SUCCESS) {
        return -1;
    }
    uint32_t clock_frequency = p_info.clock_frequency;
    uint32_t period_counts = clock_frequency / frequency;

    err = R_GPT_Stop(&OMV_GPT_TIM_HANDLE);
    if (err != FSP_SUCCESS) return -1;

    err = R_GPT_PeriodSet(&OMV_GPT_TIM_HANDLE, period_counts);
    if (err != FSP_SUCCESS) return -1;

    err = R_GPT_DutyCycleSet(&OMV_GPT_TIM_HANDLE, period_counts / 2, OMV_GPT_PIN);
    if (err != FSP_SUCCESS) return -1;

    err = R_GPT_Start(&OMV_GPT_TIM_HANDLE);
    if (err != FSP_SUCCESS) return -1;
    return 0;
}




void cam_vin_callback(capture_callback_args_t *p_args){
    vin_event_t            event            = (vin_event_t) p_args->event;
    vin_interrupt_status_t interrupt_status = (vin_interrupt_status_t) p_args->interrupt_status;

    // Diagnostics: measure VIN interrupt interval
    g_vin_callback_count++;
    uint32_t now = xTaskGetTickCountFromISR();
    if (g_vin_last_tick != 0) {
        g_vin_interval_ms = (now - g_vin_last_tick) * portTICK_PERIOD_MS;
    }
    g_vin_last_tick = now;

    if(event == VIN_EVENT_NOTIFY)
    {
        if (interrupt_status.bits.frame_complete)
        {
            g_vin_frame_complete++;

            // 池环：换缓冲 + 发布完成帧
            vin_ring_isr_frame(p_args->event_status, p_args->p_buffer);
        }
    }
}


void cam_mipi_csi_callback(mipi_csi_callback_args_t *p_args) {
}

// dmac callback（DMAC 已不再使用；ra_gen/hal_data.c 的配置仍引用此符号）
void omv_csi_dmac_callback(transfer_callback_args_t *p_args){
    (void) p_args;
}

/* 主池强制 ≥5 帧，并为 64B 对齐留余量
 * （framebuffer_resize 只保证 32B 对齐，VIN 要求图像缓冲 64B 对齐）。 */
int omv_csi_set_framebuffers(omv_csi_t *csi, size_t count) {
    (void) count;
    omv_csi_abort(csi, true, false);
    if (csi->pixformat == PIXFORMAT_INVALID) {
        return OMV_CSI_ERROR_INVALID_PIXFORMAT;
    }
    if (csi->framesize == OMV_CSI_FRAMESIZE_INVALID) {
        return OMV_CSI_ERROR_INVALID_FRAMESIZE;
    }
    size_t frame_size = (size_t) csi->resolution[csi->framesize][0] *
                        (size_t) csi->resolution[csi->framesize][1] * ra_csi_bpp(csi->pixformat);
    return framebuffer_resize(csi->fb, VIN_RING_BUFFERS, frame_size + VIN_BUF_ALIGN);
}

int omv_csi_ops_init(omv_csi_t *csi) {
    fsp_err_t err = FSP_SUCCESS;

    // VIN 的缓冲地址在第一次 snapshot 时才确定（framebuffer 池按实际 framesize
    // 分配好之后），这里只拷贝配置、不 Open。
    OMV_VIN_CFG = OMV_VIN_CFG_;
    OMV_VIN_CFG_EXTEND = OMV_VIN_CFG_EXTEND_;
    OMV_VIN_CFG_EXTEND.output_ctrl.use_runtime_buffer = 0;
    OMV_VIN_CFG.p_extend = &OMV_VIN_CFG_EXTEND;

    err = R_GPT_Open(&OMV_GPT_TIM_HANDLE, &OMV_GPT_TIM_CFG);
    if(err != FSP_SUCCESS){
        return -1;
    }
    err = R_GPT_Start(&OMV_GPT_TIM_HANDLE);
    if(err != FSP_SUCCESS){
        return -1;
    }

    // Set CSI ops.
    csi->abort = ra_csi_abort;
    csi->config = ra_csi_config;
    csi->shutdown = ra_csi_shutdown;
    csi->snapshot = ra_csi_snapshot;
    csi->isp_reset = ra_csi_isp_reset;

    // Set CSI clock ops.
    csi->clk->freq = OMV_CSI_CLK_FREQUENCY;
    csi->clk->set_freq = ra_clk_set_frequency;
    csi->clk->get_freq = ra_clk_get_frequency;

    return 0;
}
