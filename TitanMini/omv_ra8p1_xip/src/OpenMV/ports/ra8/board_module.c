/* SPDX-License-Identifier: Apache-2.0 */
/* board 模块 — 对应 Titan_Mini_Openmv/platform/openmv/board_module.c。
 * 只保留本端口有对应实现的成员: LED / usb_msc 依赖 Titan 的 led.h 与
 * titan_storage, 这里没有等价物, 未包含。 */
#include "py/runtime.h"
#include "py/mphal.h"
#include "framebuffer.h"
#include "ra8_capture.h"

// (SystemCoreClock, I-cache, D-cache, __ARM_FEATURE_MVE, MICROPY_HW_BOARD_NAME)
static mp_obj_t board_info(void) {
    mp_obj_t tuple[] = {
        mp_obj_new_int_from_uint(SystemCoreClock),
        mp_obj_new_bool((SCB->CCR & SCB_CCR_IC_Msk) != 0),
        mp_obj_new_bool((SCB->CCR & SCB_CCR_DC_Msk) != 0),
        mp_obj_new_int(__ARM_FEATURE_MVE),
        mp_obj_new_str(MICROPY_HW_BOARD_NAME, sizeof(MICROPY_HW_BOARD_NAME) - 1)
    };
    return mp_obj_new_tuple(5, tuple);
}
static MP_DEFINE_CONST_FUN_OBJ_0(board_info_obj, board_info);

static mp_obj_t board_preview(size_t n_args, const mp_obj_t *args) {
    framebuffer_t *fb = framebuffer_get(FB_STREAM_ID);
    bool previous = fb->enabled;
    if (n_args) { framebuffer_set_enabled(fb, mp_obj_is_true(args[0])); }
    return mp_obj_new_bool(previous);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(board_preview_obj, 0, 1, board_preview);

static mp_obj_t board_pipeline(size_t n_args, const mp_obj_t *args) {
    return mp_obj_new_bool(ra8_capture_pipeline(n_args ? mp_obj_is_true(args[0]) : -1));
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(board_pipeline_obj, 0, 1, board_pipeline);

// OMV-DIAG: 上一次 ra_csi_snapshot 的分段耗时（us）：
// (等帧, DMAC 搬运, cache 失效, 预览, 全程)
static mp_obj_t board_snap_us(void) {
    uint32_t values[5];
    ra8_csi_get_timing(values);
    mp_obj_t items[5];
    for (size_t i = 0; i < 5; i++) {
        items[i] = mp_obj_new_int_from_uint(values[i]);
    }
    return mp_obj_new_tuple(5, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(board_snap_us_obj, board_snap_us);

// OMV-DIAG: VIN 统计: (出帧间隔 ms, frame_complete 累计, 回调累计)
static mp_obj_t board_vin(void) {
    uint32_t values[3];
    ra8_vin_get_stats(values);
    mp_obj_t items[3];
    for (size_t i = 0; i < 3; i++) {
        items[i] = mp_obj_new_int_from_uint(values[i]);
    }
    return mp_obj_new_tuple(3, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(board_vin_obj, board_vin);

// OMV-DIAG: 上一次 IDE 预览的分段耗时（us）：(编码, 通知, 全程)
// 编码 = 缩放/拷贝 或 JPEG；通知 = 包头/解锁 + 协议事件（不含 IDE 之后取帧的 USB 传输）。
static mp_obj_t board_preview_us(void) {
    extern volatile uint32_t omv_diag_preview_encode_us;
    extern volatile uint32_t omv_diag_preview_send_us;
    extern volatile uint32_t omv_diag_preview_total_us;
    mp_obj_t items[3] = {
        mp_obj_new_int_from_uint(omv_diag_preview_encode_us),
        mp_obj_new_int_from_uint(omv_diag_preview_send_us),
        mp_obj_new_int_from_uint(omv_diag_preview_total_us),
    };
    return mp_obj_new_tuple(3, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(board_preview_us_obj, board_preview_us);

// OMV-DIAG: 内存区域边界，供脚本校验对象落点是否符合预期。
// (UMA池起, UMA池止, ML arena池起, ML arena池止,
//  DTCM快池起, DTCM快池大小, IDE流缓冲SB起, IDE流缓冲SB止)
static mp_obj_t board_mem(void) {
    extern char _uma_pool_start[], _uma_pool_end[];
    extern char _ml_arena_pool_start[], _ml_arena_pool_end[];
    extern char _sb_memory_start[], _sb_memory_end[];
    extern void omv_diag_dtcm_pool(uint32_t *addr, uint32_t *size);
    uint32_t dtcm_addr = 0;
    uint32_t dtcm_size = 0;
    omv_diag_dtcm_pool(&dtcm_addr, &dtcm_size);
    uint32_t values[8] = {
        (uint32_t) (uintptr_t) _uma_pool_start,
        (uint32_t) (uintptr_t) _uma_pool_end,
        (uint32_t) (uintptr_t) _ml_arena_pool_start,
        (uint32_t) (uintptr_t) _ml_arena_pool_end,
        dtcm_addr,
        dtcm_size,
        (uint32_t) (uintptr_t) _sb_memory_start,
        (uint32_t) (uintptr_t) _sb_memory_end,
    };
    mp_obj_t items[8];
    for (size_t i = 0; i < 8; i++) {
        items[i] = mp_obj_new_int_from_uint(values[i]);
    }
    return mp_obj_new_tuple(8, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(board_mem_obj, board_mem);

#if MICROPY_PY_ML
extern void omv_ml_get_timing(uint32_t *out /*[3]*/);

// OMV-DIAG: 上一次 model.predict() 的分段耗时（us）：(输入/预处理, NPU 推理, 输出/后处理, NPU计算+IRQ等待)
extern volatile uint32_t g_ethosu_wait_us;
static mp_obj_t board_ml_us(void) {
    uint32_t values[4];
    omv_ml_get_timing(values);
    values[3] = g_ethosu_wait_us;
    mp_obj_t items[4];
    for (size_t i = 0; i < 4; i++) {
        items[i] = mp_obj_new_int_from_uint(values[i]);
    }
    return mp_obj_new_tuple(4, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(board_ml_us_obj, board_ml_us);
#endif

static const mp_rom_map_elem_t board_dict[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_board) },
    { MP_ROM_QSTR(MP_QSTR_info),     MP_ROM_PTR(&board_info_obj) },
    { MP_ROM_QSTR(MP_QSTR_preview),  MP_ROM_PTR(&board_preview_obj) },
    { MP_ROM_QSTR(MP_QSTR_pipeline), MP_ROM_PTR(&board_pipeline_obj) },
    { MP_ROM_QSTR(MP_QSTR_snap_us),  MP_ROM_PTR(&board_snap_us_obj) },
    { MP_ROM_QSTR(MP_QSTR_vin),      MP_ROM_PTR(&board_vin_obj) },
    { MP_ROM_QSTR(MP_QSTR_preview_us), MP_ROM_PTR(&board_preview_us_obj) },
    { MP_ROM_QSTR(MP_QSTR_mem),      MP_ROM_PTR(&board_mem_obj) },
    #if MICROPY_PY_ML
    { MP_ROM_QSTR(MP_QSTR_ml_us),    MP_ROM_PTR(&board_ml_us_obj) },
    #endif
};
static MP_DEFINE_CONST_DICT(board_globals, board_dict);
const mp_obj_module_t board_module = {{&mp_type_module}, (mp_obj_dict_t *)&board_globals};
MP_REGISTER_MODULE(MP_QSTR_board, board_module);
