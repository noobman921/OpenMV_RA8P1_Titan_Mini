# Face Detection Full Range (MediaPipe BlazeFace 全范围) - SD Card 版本
# 模型: face_detection_full_range_u55_256.tflite  (Ethos-U55-256, 192x192 INT8)
# 拷贝到 SD: /sdcard/models/face_detection_full_range_u55_256.tflite
# 运行环境：OpenMV IDE
#
# 说明:
#   这是 MediaPipe 全范围人脸检测(BlazeFace full-range)，输入 192x192。
#   与短程 BlazeFace(128x128/896 anchors) 不同，它只有 2 个输出、单层 stride=4:
#       out[0] = regressor  [1, 2304, 16]   (4 box + 6 keypoints*2)
#       out[1] = classifier [1, 2304, 1]
#   锚点数 2304 = 48*48 (192/4)，每格 1 个锚点，所以 anchor_grid=[(48, 1)]。
#   因此不能直接用 ml.postprocessing.mediapipe.BlazeFace(那是短程 128 配置)，
#   这里继承通用 mediapipe_detection_postprocess 自定义锚点与输出索引。

import ml
import time
import sensor
import gc
from ml.postprocessing.mediapipe import mediapipe_detection_postprocess

# ====== 配置 ======
MODEL_PATH = "/sdcard/models/face_detection_full_range_u55_256.tflite"
THRESHOLD = 0.5


class BlazeFaceFullRange(mediapipe_detection_postprocess):
    # scores=[1], cords=[0]：本模型输出顺序是 regressor 在前、classifier 在后
    def __init__(self, threshold=0.5, nms_threshold=0.1, nms_sigma=0.1):
        super().__init__(threshold=threshold,
                         anchor_grid=[(48, 1)],   # 192/4=48, 1 scale -> 2304 anchors
                         scores=[1], cords=[0],
                         nms_threshold=nms_threshold, nms_sigma=nms_sigma)


# ====== 初始化 ======
sensor.reset()
sensor.set_framesize(sensor.QVGA)
sensor.set_pixformat(sensor.RGB565)
sensor.skip_frames(time=1000)

# ====== 加载模型 ======
print("=" * 50)
print("模型路径: %s" % MODEL_PATH)
gc.collect()
mem_before = gc.mem_alloc()
load_start = time.ticks_ms()
model = ml.Model(MODEL_PATH, postprocess=BlazeFaceFullRange(threshold=THRESHOLD))
load_time = time.ticks_diff(time.ticks_ms(), load_start)
mem_after = gc.mem_alloc()

print("加载耗时: %d ms" % load_time)
print("内存占用: %.1f KB" % ((mem_after - mem_before) / 1024.0))
print("输入形状: %s" % str(model.input_shape))
print("输出形状: %s" % str(model.output_shape))
print(model)
print("=" * 50)
print()

# ====== 性能统计 ======
frame_count = 0
time_sum = 0
clock = time.clock()

# ====== 主循环 ======
while True:
    clock.tick()
    t_start = time.ticks_ms()
    img = sensor.snapshot()

    detect_count = 0
    # faces: list of ((x, y, w, h), score, keypoints)
    for r, score, keypoints in model.predict([img]):
        img.draw_rectangle(r, color=(0, 0, 255), thickness=2)
        img.draw_string((r[0], r[1] - 12), "%.2f" % score, color=(0, 0, 255))
        # 6 个关键点: 右眼、左眼、鼻、嘴、右耳、左耳
        for i in range(keypoints.shape[0]):
            img.draw_circle((int(keypoints[i][0]), int(keypoints[i][1]), 2),
                            color=(255, 0, 0), thickness=1)
        detect_count += 1

    elapsed = time.ticks_diff(time.ticks_ms(), t_start)
    time_sum += elapsed
    frame_count += 1

    if frame_count % 30 == 0:
        print("[%4d 帧] 平均: %.1f ms (%.1f fps) | 人脸: %d" %
              (frame_count, time_sum / 30.0, clock.fps(), detect_count))
        time_sum = 0
