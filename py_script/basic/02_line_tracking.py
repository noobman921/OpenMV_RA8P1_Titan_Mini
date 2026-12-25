import csi
import time

csi0 = csi.CSI()
csi0.reset()
csi0.pixformat(csi.RGB565)
csi0.framesize(csi.QVGA)
csi0.snapshot(time=2000)

# 黑线阈值（需根据实际光照调整）
GROUND_THRESHOLD = (0, 30, -22, 23, -128, 80)
ROI = (0, 50, 160, 20)  # 只扫描图像下方区域

clock = time.clock()
while True:
    clock.tick()
    img = csi0.snapshot()
    centre = img.width() / 2
    blobs = img.find_blobs([GROUND_THRESHOLD], roi=ROI, merge=True)
    if blobs:
        largest = max(blobs, key=lambda b: b.pixels)
        img.draw_cross((largest.cx, largest.cy), color=(0, 255, 0))
        line_pos = largest.cx - centre
        print("line_pos=%d" % line_pos)
    print(clock.fps(), "fps")
