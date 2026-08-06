# RK3568 IMX415 V4L2 Subdev 项目总结

> 项目状态：核心采集链路已跑通  
> 最后核对：2026-07-28，当前驱动可成功交叉编译

## 目录

1. 项目目标与当前状态
2. 主要文件
3. 当前模式参数
4. 驱动主要结构
5. V4L2 Controls
6. 设备树
7. RKISP 异步绑定的开发期处理
8. RKAIQ 适配
9. 编译与部署
10. 上板验证
11. 图像采集与查看
12. 存储介质注意事项
13. 常见问题速查
14. 当前限制与后续建议
15. 建议的最终交付清单

## 1. 项目目标与当前状态

本项目在 RK3568 Linux 5.10 平台上实现了一个可独立编译、动态加载的 IMX415 V4L2 Sensor Subdev 驱动，并打通了以下链路：

```text
IMX415
  → I2C 控制 / MIPI CSI-2 RAW10 数据
  → Rockchip CSI2 D-PHY
  → RKISP
  → RKAIQ（AE、AWB、ISP 参数）
  → /dev/video0（NV12）
  → 图像保存或视频编码
```

当前已经完成：

- IMX415 上电、复位、外部时钟和 I2C 通信。
- 3864×2192、RAW10、4 Lane、线性模式寄存器初始化。
- V4L2 Subdev、Media Entity、Pad 和异步注册。
- RKISP、CSI2 D-PHY、Sensor 的 Media Controller 链路。
- 格式、分辨率、帧间隔枚举。
- Exposure、Analogue Gain、HBLANK、VBLANK、Pixel Rate、Link Frequency 控件。
- RKAIQ 所需的 Sensor 命名和 `RKMODULE_GET_MODULE_INFO`。
- 3864×2192 到 3840×2160 的居中裁剪。
- RKAIQ IQ 文件匹配、AE/AWB 生效以及 NV12 图像采集。

当前实现适合作为学习和开发版本。运行时电源管理、HDR、翻转、自动加载等生产化能力仍可继续完善。

## 2. 主要文件

| 文件 | 作用 |
| --- | --- |
| `imx415_subdev.c` | IMX415 V4L2 Subdev 驱动 |
| `Makefile` | 外部内核模块编译 |
| `rk3568-atk-evb1-ddr4-v10-linux.dts` | IMX415 设备树节点和 MIPI endpoint |
| `kernel/drivers/media/platform/rockchip/isp/dev.c` | RKISP 异步等待项的开发期处理 |
| `kernel/drivers/media/i2c/imx415.c` | Rockchip BSP 原厂 IMX415 驱动，寄存器和行为的重要参考 |
| `/etc/iqfiles/imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json` | 当前模组使用的 RKAIQ IQ 文件 |

## 3. 当前模式参数

| 参数 | 当前值 |
| --- | --- |
| Sensor 输出尺寸 | 3864×2192 |
| ISP/IQ 有效裁剪尺寸 | 3840×2160 |
| Media Bus 格式 | `MEDIA_BUS_FMT_SGBRG10_1X10` |
| MIPI Lane 数 | 4 |
| 每像素位数 | 10 bit |
| Link Frequency | 446 MHz |
| 线速率 | 约 891 Mbps/Lane |
| Pixel Rate | `446 MHz × 2 × 4 / 10` |
| 最大帧率 | 30 fps |
| HTS | 8800（沿用 Rockchip BSP 的 V4L2 表示） |
| 默认 VTS | 2250 |
| 默认 VBLANK | `2250 - 2192 = 58` |
| XVCLK | 37.125 MHz |
| I2C | `i2c4`, 地址 `0x1a` |

寄存器表和模式参数主要参考：

1. Rockchip BSP 的 `kernel/drivers/media/i2c/imx415.c`。
2. Sony IMX415 数据手册和寄存器说明。
3. 模组厂商提供的初始化表和 IQ 文件。

`0x311a` 是 `INCKSEL4`，可以用于初步检查 I2C 通信，但它不是可靠的芯片 ID。当前驱动读取其复位值 `0xe0`，不应仅凭该值不同就认定 Sensor 不存在。

## 4. 驱动主要结构

### 4.1 `probe()` 流程

当前 `imx415_probe()` 的主要步骤为：

```text
解析设备树模组信息
  → 获取 XVCLK、reset GPIO、power GPIO
  → 初始化 mutex
  → Sensor 上电并解除复位
  → 读取 0x311a 检查 I2C 通信
  → v4l2_i2c_subdev_init()
  → 初始化 V4L2 Controls
  → 初始化一个 Source Pad
  → v4l2_async_register_subdev_sensor_common()
```

Sensor 实体需要设置：

```c
imx415->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
imx415->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
imx415->pad.flags = MEDIA_PAD_FL_SOURCE;
```

### 4.2 V4L2 Subdev 与 `/dev/videoX`

Sensor 驱动注册的是 Subdev，因此它通常创建：

```text
/dev/v4l-subdevX
```

它不会直接创建用于图像采集的 `/dev/videoX`。`/dev/video0` 等节点由 RKISP 创建。

因此，`probe success` 只说明 I2C 驱动已经绑定，不等于整条视频链路已经完成。完整成功还应看到：

- Sensor 对应的 `/dev/v4l-subdevX`。
- `media-ctl` 中 Sensor → D-PHY → RKISP 的 ENABLED 链路。
- `/dev/video0` 可以成功 `VIDIOC_STREAMON`。

### 4.3 `fwnode` 与异步匹配

`v4l2_i2c_subdev_init()` 会将 I2C 设备的 firmware node 关联到 Subdev：

```c
imx415->sd.fwnode == dev_fwnode(&client->dev)
```

两者通常都指向设备树中的：

```text
/i2c@fe5d0000/imx415@1a
```

`v4l2_async_register_subdev_sensor_common()` 使用该 fwnode 与 RKISP/D-PHY notifier 中等待的 endpoint 匹配。

设备树 endpoint 的 `remote-endpoint` 必须双向对应。可以在运行中的设备树里比较两端 phandle：

```bash
od -An -tx1 -v /sys/firmware/devicetree/base/.../remote-endpoint
```

### 4.4 Pad、格式和裁剪

Sensor 只有一个 Source Pad，编号为 0。Pad Ops 当前实现：

- `enum_mbus_code`
- `enum_frame_size`
- `enum_frame_interval`
- `get_fmt`
- `set_fmt`
- `get_selection`

IMX415 实际输出 3864×2192，但 IQ 文件按 3840×2160 标定。`get_selection()` 返回：

```text
left   = 12
top    = 16
width  = 3840
height = 2160
```

即：

```c
left = ((3864 - 3840) / 2 / 4) * 4;  /* 12 */
top  = ((2192 - 2160) / 2 / 4) * 4;  /* 16 */
```

这是本项目中的关键修正。缺少 `get_selection()` 时，RKISP 曾自动得到：

```text
crop:(4,0)/3856x2192
```

它与 IQ 文件的 3840×2160 不一致，RKAIQ 会报告：

```text
ALSC:E:can't find 3864x2192 in lscResName
```

并可能在 RKAIQ 生效后产生固定黑带。正确裁剪后应看到接近：

```text
fmt:SGBRG10_1X10/3864x2192
crop:(12,16)/3840x2160
```

`struct v4l2_subdev_selection *sel` 是裁剪查询的输入/输出结构。RKISP 填写 `pad`、`which` 和 `target`，Sensor 驱动将裁剪矩形写入 `sel->r`。

### 4.5 开关流

`imx415_s_stream()` 是 V4L2 对外的开关流入口。

开流顺序：

```text
写 global 寄存器表
  → 写当前模式寄存器表
  → 将当前 Control 值写入 Sensor
  → 0x3000 = 0x00，进入 Streaming
```

关流：

```text
0x3000 = 0x01，进入 Standby
```

`imx415_s_stream()` 持有 `imx415->mutex`，而 `ctrl_handler.lock` 也指向同一个 mutex。因此开流时使用：

```c
__v4l2_ctrl_handler_setup(&imx415->ctrl_handler);
```

这里必须使用带双下划线的版本，因为外层已经持锁；若改成会自动加锁的版本，可能重复获取同一把 mutex 并死锁。

## 5. V4L2 Controls

### 5.1 Link Frequency 与 Pixel Rate

RKISP 打开管线时需要 Sensor 提供 Pixel Rate。缺少该控件时会出现：

```text
rkisp-vir0: No pixel rate control in subdev
rkisp-vir0: open cif pipeline failed -32
```

计算方式：

```text
Pixel Rate = Link Frequency × 2 × Lane 数 / Bits Per Sample
```

当前为：

```text
446 MHz × 2 × 4 / 10
```

### 5.2 Exposure

`ctrl->val` 是 V4L2 Control 当前要求设置的曝光行数。

线性模式下：

```text
SHR0 = 当前 VTS - 曝光行数
```

然后将 SHR0 写入：

```text
0x3050：低 8 位
0x3051：中 8 位
0x3052：高 4 位
```

SHR0 是快门位置/曝光控制值，虽然寄存器名字不是“曝光时长”，但曝光行数由 `VTS - SHR0` 决定。

### 5.3 Analogue Gain

模拟增益写入：

```text
0x3090：低 8 位
0x3091：高位
```

当前范围：

```text
0x00 ～ 0xf0
```

注意：当前自定义驱动的 `IMX415_GAIN_DEFAULT` 为 `0x40`，Rockchip BSP 的默认值通常为 `0x00`。需要确认这是有意保留的初始增益，还是应恢复为 BSP 默认值。RKAIQ 启动后通常会重新控制增益。

### 5.4 VBLANK

```text
VTS = height + VBLANK
```

VTS 写入：

```text
0x3024：低 8 位
0x3025：中 8 位
0x3026：高 4 位
```

VBLANK 改变后，最大曝光范围也必须更新：

```text
exposure_max = height + vblank - 8
```

在当前模式下，帧率可近似理解为：

```text
fps ≈ 30 × 2250 / (2192 + VBLANK)
```

VBLANK 增大只会延长帧间隔、降低帧率，不会作为黑色图像行被 ISP 保存。

### 5.5 HBLANK

当前 HBLANK 为固定值：

```text
8800 - 3864 = 4936
```

建议创建后标记为只读：

```c
if (imx415->hblank)
    imx415->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;
```

## 6. 设备树

核心节点如下：

```dts
&i2c4 {
    status = "okay";

    imx415: imx415@1a {
        status = "okay";
        compatible = "megumi,imx415-megumi";
        reg = <0x1a>;

        clocks = <&cru CLK_CIF_OUT>;
        clock-names = "xvclk";
        pinctrl-names = "default";
        pinctrl-0 = <&cif_clk>;
        power-domains = <&power RK3568_PD_VI>;

        reset-gpios = <&gpio3 RK_PB6 GPIO_ACTIVE_LOW>;
        power-gpios = <&gpio4 RK_PB4 GPIO_ACTIVE_HIGH>;

        rockchip,camera-module-index = <0>;
        rockchip,camera-module-facing = "back";
        rockchip,camera-module-name = "CMK-OT1522-FG3";
        rockchip,camera-module-lens-name =
            "CS-P1150-IRC-8M-FAU";

        port {
            imx415_out: endpoint {
                remote-endpoint = <&mipi_in_ucam1>;
                data-lanes = <1 2 3 4>;
            };
        };
    };
};
```

注意事项：

1. `compatible` 必须与驱动 `of_match_table` 完全一致。
2. 自定义 compatible 避免了原厂 `sony,imx415` 驱动抢占同一设备。
3. DTS 和所包含的 DTSI 最终会合并，不能在同一个 I2C 地址保留两个启用的 Sensor 节点。
4. 注释 Sensor 节点后，还必须检查其他位置是否存在 `&label` 引用；否则 DTC 会报 `Label or path ... not found`。
5. `remote-endpoint` 必须双向连接，且 Lane 数与驱动一致。
6. `module-name`、`lens-name` 需要与 IQ 文件名一致。

## 7. RKISP 异步绑定的开发期处理

RKISP 内核驱动默认可能在 late init 阶段清除尚未绑定的异步等待项。如果 RKISP 在启动时已经初始化，而 IMX415 驱动稍后才通过 `insmod` 加载，Sensor 即使 `probe success`，也可能无法再加入 Media Graph。

本项目开发阶段在：

```text
kernel/drivers/media/platform/rockchip/isp/dev.c
```

中用 `#if 0` 暂时禁用了：

```c
late_initcall_sync(rkisp_clr_unready_dev);
```

禁用后，动态加载 Sensor 时可以看到：

```text
dphy0 matches m00_b_imx415 4-001a:bus type 5
rkisp-vir0: Async subdev notifier completed
```

这是开发期方案。生产环境建议：

- 将 Sensor 驱动内建到内核，或确保它在 RKISP 清除等待项之前加载。
- 将设备树和驱动一起固化到启动镜像。
- 评估后恢复 RKISP 原始 late-init 行为，避免全局改变异步 notifier 生命周期。

## 8. RKAIQ 适配

### 8.1 Subdev 名称

RKAIQ 要求 Sensor 实体名类似：

```text
m00_b_imx415 4-001a
```

命名规则：

```text
m<module-index>_<b/f>_<sensor-name> <I2C-device-name>
```

其中：

- `b`：back
- `f`：front

修改 `of_match_table` 或 I2C driver 名称不能替代该格式，因为它们负责驱动匹配，不负责 RKAIQ 的 Sensor 实体识别。

### 8.2 模组信息 ioctl

RKAIQ 通过 `RKMODULE_GET_MODULE_INFO` 获取：

```text
sensor = imx415
module = CMK-OT1522-FG3
lens   = CS-P1150-IRC-8M-FAU
```

对应 IQ 文件：

```text
/etc/iqfiles/imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json
```

### 8.3 启动 RKAIQ

只有一个串口会话时，将 RKAIQ 放到后台：

```bash
/usr/bin/rkaiq_3A_server >/tmp/rkaiq.log 2>&1 &
echo $! >/tmp/rkaiq.pid
```

确认：

```bash
ps -ef | grep -i '[r]kaiq'
cat /tmp/rkaiq.log
```

成功日志应包含：

```text
rk_aiq_uapi_sysctl_init success
rk_aiq_uapi_sysctl_prepare success
rk_aiq_uapi_sysctl_start success
iq:/etc/iqfiles/imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json
```

RKAIQ 的作用不只是自动亮度：

- AE：自动曝光和增益。
- AWB：自动白平衡，修正偏绿、偏红。
- AF：自动对焦；当前固定焦模组不支持。
- ISP 参数：去马赛克、CCM、Gamma、降噪、锐化、镜头阴影校正等。

无 RKAIQ 时图像能够采集，但通常偏绿，因为 RAW Bayer 只经过默认 ISP 处理，没有正确 AWB/CCM。

### 8.4 常见非致命日志

| 日志 | 含义 |
| --- | --- |
| `Bad media topology for /dev/media1...` | RKAIQ 扫描了其他 media 设备；只要 `/dev/media0` 初始化成功可暂时忽略 |
| `failed to set hflip` | 当前驱动未实现 `V4L2_CID_HFLIP` |
| `failed to set hdr mode 0` | 当前驱动未实现 RKAIQ 的 HDR 配置 ioctl；线性模式仍可运行 |
| `focus is not supported` | 当前模组没有对焦执行器 |
| `invalid main scene len` | IQ 场景配置/解析警告；若后续 init、prepare、start 成功则不是当前阻塞点 |

### 8.5 动态帧率

当前 IQ 文件包含：

```json
"AecFrameRateMode": {
    "isFpsFix": 0,
    "FpsValue": 25
}
```

因此 RKAIQ 在暗环境中可能增大 VBLANK、延长曝光并降低帧率，画面会显得卡顿或像慢动作。

如果必须固定 30 fps，可在充分验证后改为：

```json
"AecFrameRateMode": {
    "isFpsFix": 1,
    "FpsValue": 30
}
```

代价是暗环境中只能提高增益，图像可能更暗或噪声更大。

## 9. 编译与部署

### 9.1 编译外部模块

```bash
cd /home/megumi/linux/rk3568/imx_subdev

make build \
  ARCH=arm64 \
  CROSS_COMPILE=/home/megumi/rk3568_sdk/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-
```

输出：

```text
imx415_subdev.ko
```

当前代码已经用上述命令成功编译。

### 9.2 设备树和内核镜像

单独编译 DTB 时可在 SDK 内核目录执行：

```bash
cd /home/megumi/rk3568_sdk/kernel

make ARCH=arm64 \
  CROSS_COMPILE=/home/megumi/rk3568_sdk/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu- \
  rockchip/rk3568-atk-evb1-ddr4-v10-linux.dtb \
  -j24
```

如果开发板从 FIT `boot.img` 加载内核和 DTB，仅生成 DTB 还不够，需要使用 SDK 的打包流程重新生成并烧写 `boot.img`。打包脚本应从 SDK 根目录执行，避免 `rkbin/tools/mkimage` 等相对路径失效：

```bash
cd /home/megumi/rk3568_sdk
./build.sh kernel
```

### 9.3 模块重新加载

重新加载前应停止采集和 RKAIQ：

```bash
kill "$(cat /tmp/rkaiq.pid)" 2>/dev/null
rmmod imx415_subdev
insmod /path/to/imx415_subdev.ko
```

## 10. 上板验证

### 10.1 驱动和设备树

```bash
dmesg | grep -i -E 'imx415|dphy0 matches|async'

lsmod | grep imx415_subdev

readlink -f /sys/bus/i2c/devices/4-001a/driver

tr '\0' '\n' \
  </sys/bus/i2c/devices/4-001a/of_node/compatible
```

### 10.2 查找正确的 Subdev 节点

`/dev/v4l-subdevX` 编号可能变化，不应永久假设是 3：

```bash
for f in /sys/class/video4linux/v4l-subdev*/name; do
    echo "$f: $(cat "$f")"
done
```

注意设备名是 `v4l`（数字 4 + 小写字母 l），不是 `v41`（数字 1）。

### 10.3 Media Graph

```bash
media-ctl -p -d /dev/media0
```

关键链路：

```text
m00_b_imx415 4-001a
  → rockchip-csi2-dphy0
  → rkisp-csi-subdev
  → rkisp-isp-subdev
  → rkisp_mainpath
  → /dev/video0
```

### 10.4 Controls

```bash
v4l2-ctl -d /dev/v4l-subdev3 --list-ctrls

v4l2-ctl -d /dev/v4l-subdev3 \
  --get-ctrl exposure,analogue_gain,horizontal_blanking,vertical_blanking
```

应至少包含：

```text
link_frequency
pixel_rate
exposure
analogue_gain
horizontal_blanking
vertical_blanking
```

### 10.5 实际帧率

```bash
time v4l2-ctl -d /dev/video0 \
  --set-fmt-video=width=1920,height=1080,pixelformat=NV12 \
  --stream-mmap=8 \
  --stream-count=300 \
  --stream-to=/dev/null
```

参考：

```text
约 10 秒 → 30 fps
约 12 秒 → 25 fps
约 20 秒 → 15 fps
```

## 11. 图像采集与查看

### 11.1 保存一帧 NV12

```bash
v4l2-ctl -d /dev/video0 \
  --set-fmt-video=width=1920,height=1080,pixelformat=NV12 \
  --stream-mmap=8 \
  --stream-skip=60 \
  --stream-count=1 \
  --stream-to=/tmp/imx415_1920x1080_nv12.yuv
```

一帧大小必须为：

```text
1920 × 1080 × 1.5 = 3110400 字节
```

检查：

```bash
stat -c '%s' /tmp/imx415_1920x1080_nv12.yuv
```

### 11.2 在 WSL 中查看

```bash
ffplay \
  -f rawvideo \
  -pixel_format nv12 \
  -video_size 1920x1080 \
  -framerate 30 \
  imx415_1920x1080_nv12.yuv
```

转换 PNG：

```bash
ffmpeg \
  -f rawvideo \
  -pixel_format nv12 \
  -video_size 1920x1080 \
  -i imx415_1920x1080_nv12.yuv \
  -frames:v 1 \
  imx415.png
```

YUV 是无文件头的原始数据，查看时必须手动指定正确的像素格式、尺寸和帧率。

### 11.3 原始 NV12 录像

10 秒、30 fps、300 帧：

```bash
v4l2-ctl -d /dev/video0 \
  --set-fmt-video=width=1920,height=1080,pixelformat=NV12 \
  --stream-mmap=8 \
  --stream-skip=60 \
  --stream-count=300 \
  --stream-to=/userdata/imx415_10s.yuv
```

正确大小：

```text
3110400 × 300 = 933120000 字节
```

约为 890 MiB，持续写入带宽约 89 MiB/s。长期录像应优先使用 RK3568 MPP 硬件编码为 H.264/H.265。

## 12. 存储介质注意事项

### 12.1 `df` 与 `fdisk` 的区别

- `fdisk -l` 显示分区大小。
- `df -h` 显示分区内部文件系统可用容量。

曾出现分区已为 58 GB，但 FAT32 文件系统仍只有 100 MB 的情况。仅扩大分区不会自动扩大文件系统，需要备份后重新创建或扩展文件系统。

### 12.2 安全复制和拔卡

跨文件系统的 `mv` 实际执行“复制 + 删除源文件”。建议先 `cp`，校验成功后再删除源文件：

```bash
cp source.yuv /home/megumi/tf_card/
sync

stat -c '%n: %s' \
  source.yuv \
  /home/megumi/tf_card/source.yuv

sha256sum \
  source.yuv \
  /home/megumi/tf_card/source.yuv
```

拔卡前：

```bash
sync
umount /home/megumi/tf_card
```

必须等待 `umount` 成功。FAT32 单文件上限为 4 GB，1080p30 原始 NV12 很快会超过限制。

## 13. 常见问题速查

| 现象 | 主要原因 | 处理 |
| --- | --- | --- |
| `probe success`，但没有新的 Sensor Subdev | 只完成 I2C 绑定；async notifier 未匹配 | 检查 endpoint、fwnode、RKISP late-init 等待项 |
| Sensor 出现在 Media Graph，但没有完整链路 | 设备树 endpoint 或 ISP/D-PHY 节点未连接 | 检查双向 `remote-endpoint` 和 `data-lanes` |
| `No pixel rate control in subdev` | 缺少 `V4L2_CID_PIXEL_RATE` | 注册 Link Frequency 和 Pixel Rate |
| `VIDIOC_STREAMON: Broken pipe` | RKISP 无法建立 Sensor 管线 | 查看 Pixel Rate、Media Graph 和 dmesg |
| 图像很暗 | 曝光/增益未实现或 RKAIQ 未运行 | 检查 Exposure、Analogue Gain 和 RKAIQ |
| 图像偏绿 | AWB/CCM 未生效 | 启动 RKAIQ，并确认 IQ 文件匹配 |
| RKAIQ 启动后出现固定黑带 | Sensor 输出尺寸与 IQ 裁剪尺寸不一致 | 实现 `get_selection()`，裁剪到 3840×2160 |
| 规则横向明暗带随帧移动 | LED、日光灯或屏幕 PWM 频闪 | 换自然光验证，检查 50/60 Hz 防频闪和曝光 |
| 感觉像慢动作 | RKAIQ 动态增大 VBLANK、降低帧率 | 查询 VBLANK，测量实际帧率，按实际 fps 播放 |
| FFplay 报 `Invalid buffer size` | YUV 文件结尾存在残缺帧 | 用帧大小检查文件是否被截断 |
| 890 MiB 文件复制后只剩一小部分 | 目标文件系统已满、复制中断或未刷盘 | 检查 `df`，使用 `cp` + `sync` + 哈希校验 |
| DTC 报 label not found | 节点被注释，但其他地方仍引用 label | 搜索所有 `&label` 并同步修改 |

## 14. 当前限制与后续建议

当前尚未实现或需要进一步确认：

1. `V4L2_CID_HFLIP`、`V4L2_CID_VFLIP`。
2. `RKMODULE_SET_HDR_CFG` 和 HDR 模式。
3. Runtime PM、Regulator 和按需上下电。
4. 多分辨率、多帧率模式切换。
5. Sensor 真正芯片 ID 的可靠检测。
6. `HBLANK` 的只读标志。
7. 默认模拟增益 `0x40` 是否应恢复到 BSP 的 `0x00`。
8. `MODULE_DEVICE_TABLE(of, ...)`，用于模块自动加载。
9. `imx415_init()` 应返回 `i2c_register_driver()` 的实际错误码。
10. 去除开发期 `printk` 和调试日志，统一使用 `dev_dbg/dev_info/dev_err`。
11. 将动态加载依赖的 RKISP late-init 修改替换为正式启动顺序方案。

## 15. 建议的最终交付清单

- 保存驱动源码、设备树修改和 RKISP 开发期补丁。
- 保存匹配的 IQ 文件，并记录其来源和版本。
- 在 README 中记录交叉编译器、内核 commit 和板卡版本。
- 保存一份成功的 `media-ctl -p` 输出。
- 保存一份 RKAIQ 成功启动日志。
- 保存一张正常颜色图片和一段短视频作为回归样本。
- 创建 Git commit/tag，确保后续修改可以回退到当前可用状态。
