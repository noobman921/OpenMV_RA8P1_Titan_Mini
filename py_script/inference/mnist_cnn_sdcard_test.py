# MNIST 手写数字 CNN - SD Card 版本
# 模型: mnist_cnn_u55_256.tflite  (Ethos-U55-256, 28x28 灰度 INT8)
# 拷到 SD: /sdcard/models/mnist_cnn_u55_256.tflite  (+ 同名 .txt 标签)
# 运行环境：OpenMV IDE
#
# 说明: 极小（权重 8.5KB，张量 13KB），纯 NPU。输入灰度 28x28，值域[0,1]。
#       模型输出 10 个 logits（无 softmax），这里手动 softmax 显示置信度。
#       整帧缩放后送模型，仅做推理/性能演示；正对镜头的单字符效果才好。

import ml
import sensor
import time
import math

MODEL_PATH = "/sdcard/models/mnist_cnn_u55_256.tflite"

sensor.reset()
sensor.set_pixformat(sensor.RGB565)
sensor.set_framesize(sensor.QVGA)
sensor.skip_frames(time=1000)

model = ml.Model(MODEL_PATH)
print(model)
print("labels:", model.labels)

clock = time.clock()
last = time.ticks_ms()
while True:
    clock.tick()
    img = sensor.snapshot()

    scores = model.predict([img])[0]
    if hasattr(scores, "flatten"):
        scores = scores.flatten()
    vals = list(scores)

    best = 0
    for i in range(1, len(vals)):
        if vals[i] > vals[best]:
            best = i

    # softmax（logits -> 概率）
    m = max(vals)
    ex = [math.exp(v - m) for v in vals]
    tot = sum(ex)
    conf = ex[best] / tot if tot > 0 else 0.0

    name = model.labels[best] if (model.labels and best < len(model.labels)) else str(best)
    img.draw_string((5, 5), "%s  %.2f" % (name, conf), color=(0, 255, 0), scale=2)

    if time.ticks_diff(time.ticks_ms(), last) >= 1000:
        print("digit %s  conf %.2f  %.1f fps" % (name, conf, clock.fps()))
        last = time.ticks_ms()
