# w202ds-camera-driver（摄像头）

```text
camera/
├── build.mk
├── devicetree/
├── source/w202-capture/     # 双路传感器、CSI、DCAM 与 V4L2 采集
├── source/w202-flash/       # 独立 AW36518A LED class 驱动
├── userspace/              # udev 权限模板与离线安装入口
└── README.md
```

| 功能 | 可用性 | 问题描述 |
| --- | --- | --- |
| 摄像头识别 | 已上机 | 后置 GC13A0、前置 SC520CS。 |
| 图像采集与预览 | 已上机 | 1280×720 YUYV 或 RAW10，双路同时约 30 fps；后置 YUYV 用 1920×1080 中心画面缩放。 |
| 拍照 | 已上机 | 两路可由 Kamoso 取景并保存 1280×720 JPEG。 |
| 后置手电筒 | 驱动与构建入口已提供 | AW36518A，标准 LED class，0 关闭、1～8 亮度；当前整合版待实机验证。拍照闪光与预闪未实现。 |

用匹配的 W202DS 内核输出构建：

```sh
make -C Devices KDIR=/path/to/kernel-output OUT=/path/to/modules w202ds-camera-capture
cc -Wall -Wextra -Werror -O2 Devices/camera/userspace/tests/capture-check.c -o capture-check
```

用户态层安装模块加载配置，默认注册两路 V4L2 节点。用
`cat /sys/class/video4linux/video*/name` 核对节点，分别运行
`./capture-check /dev/video1 30 /dev/null YUYV` 和对应的前置节点；也可将格式改成 `pgAA`。
YUYV 提供自动曝光、白平衡和后置自动对焦，RAW10 保留原始 Bayer 数据。传感器只在取景时供电。
模块参数 `front_enabled`、`rear_enabled` 可分别停止或阻止取景。

手电筒通过独立的 `sprd,flash-aw36518a_gpio` 节点工作，构建目标为
`w202ds-camera-flash`，安装和接口见 [userspace README](userspace/README.md)。
