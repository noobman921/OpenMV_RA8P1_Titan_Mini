# MobileNetV2 0.35 @96 ImageNet 分类 - SD Card 版本
# 模型: mnv2_035_96_u55_256.tflite  (Ethos-U55-256, 96x96 RGB INT8)
# 拷到 SD: /sdcard/models/mnv2_035_96_u55_256.tflite  (+ 同名 .txt 标签, 1000 行)
# 运行环境：OpenMV IDE
#
# 说明: 纯 NPU，张量仅 ~144KB。输入 96x96 RGB，预处理 [-1,1]（ml 按模型
#       输入量化自动处理）。输出 1000 类 softmax 概率。

import ml
import sensor
import time

MODEL_PATH = "/sdcard/models/mnv2_035_96_u55_256.tflite"
TOP_K = 3

sensor.reset()
sensor.set_pixformat(sensor.RGB565)
sensor.set_framesize(sensor.QVGA)
sensor.skip_frames(time=1000)

model = ml.Model(MODEL_PATH)
print(model)
print("labels:", (model.labels[0:3] if model.labels else None))

clock = time.clock()
last = time.ticks_ms()
while True:
    clock.tick()
    img = sensor.snapshot()

    scores = model.predict([img])[0]
    if hasattr(scores, "flatten"):
        scores = scores.flatten()
    vals = list(scores)

    order = sorted(range(len(vals)), key=lambda i: vals[i], reverse=True)

    text = ""
    for i in range(TOP_K):
        idx = order[i]
        name = model.labels[idx] if (model.labels and idx < len(model.labels)) else str(idx)
        text += "%s %.2f  " % (name, float(vals[idx]))

    img.draw_string((5, 5), text[:40], color=(0, 255, 0))

    if time.ticks_diff(time.ticks_ms(), last) >= 1000:
        print(text, "%.1f fps" % clock.fps())
        last = time.ticks_ms()
