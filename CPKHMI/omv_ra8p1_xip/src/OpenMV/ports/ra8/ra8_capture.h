#ifndef RA8_CAPTURE_H
#define RA8_CAPTURE_H
#include <stdbool.h>
#include <stdint.h>

// 采集流水线开关。enable < 0 只查询。关闭时 ra_csi_snapshot 返回前 abort,
// VIN 不在后台连续采集, 下次 snapshot 会重新启动。
// (对应 Titan_Mini_Openmv/platform/include/ra8_capture.h 的 ra8_capture_pipeline)
bool ra8_capture_pipeline(int enable);

// ---------------------------------------------------------------------------
// OMV-DIAG: 分段计时（纯诊断，不改变数据通路；只有几次 SysTick 读数）
// ---------------------------------------------------------------------------
// out[0] = 等帧     out[1] = DMAC 搬运   out[2] = cache 失效
// out[3] = 预览     out[4] = ra_csi_snapshot 全程        单位 us
// 取的是【上一次】ra_csi_snapshot 的值（无符号差，32 位 us 回绕安全）。
void ra8_csi_get_timing(uint32_t *out /*[5]*/);

// VIN 统计：out[0] = 出帧间隔 ms  out[1] = frame_complete 累计
//           out[2] = 回调累计
void ra8_vin_get_stats(uint32_t *out /*[3]*/);

#endif
