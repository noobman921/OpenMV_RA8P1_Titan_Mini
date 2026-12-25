import csi
import time

csi0 = csi.CSI()
csi0.reset()
csi0.pixformat(csi.RGB565)
csi0.framesize(csi.QVGA)
csi0.snapshot(time=2000)
csi0.auto_gain(False)
csi0.auto_whitebal(False)

# LAB 阈值：红色
thresholds = [(30, 100, 15, 127, 15, 127)]

clock = time.clock()
while True:
    clock.tick()
    img = csi0.snapshot()
    blobs = img.find_blobs(thresholds, pixels_threshold=200, area_threshold=200)
    if blobs:
        largest = max(blobs, key=lambda b: b.pixels)
        img.draw_rectangle(largest.rect, color=(255, 0, 0))
        img.draw_cross((largest.cx, largest.cy), color=(0, 255, 0))
        print("cx=%d cy=%d pixels=%d" % (largest.cx, largest.cy, largest.pixels))
    print(clock.fps(), "fps")
