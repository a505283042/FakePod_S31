# R149.3-DUAL.4 双 CS43131 首板固件

基线：FakePod_S31 最新研发分支 feat/a2dp-sink-aac-sbc @ 9dbc19d44e2be40166da6bd940d2d40a41f8554d（2026-12-10）；独立硬件分支，保留蓝牙音频、睡眠定时和手机遥控的新功能。旧 V1 单 DAC 板不适用。
此版仅适配板级音频、按键、USB 路由及相应设置，不变更解码器、PCM 布局、I2S DMA、曲库或 UI 主架构。

## 硬件与交互

| 项 | 配置 |
|---|---|
| I2C1 | SDA55 / SCL54；左 DAC 0x30、右 DAC 0x31（7-bit） |
| I2S1 | DATA50 / LRCK51 / BCK52，原 stereo 32-bit slots |
| DAC RESET | GPIO53，共用低有效 |
| MCLK | 24.576 MHz 外部有源时钟，经 LMK1C1102 分配，内部 XTAL 关闭 |
| 输出 | 每颗 DAC 独立差分单声道，L+/L−/R+/R−，仅 4.4mm |
| K3 | GPIO60，上/上一首，低有效 |
| K1 | GPIO61，下/下一首，低有效；长按仍为唤醒/解锁/屏幕菜单 |
| PWRKEY | AXP2101 短按在音量/切歌之间切换，长按仍执行关机收尾 |
| USB SEL | GPIO1，低=USB Serial/JTAG 下载，高=USB OTG 数据；外部下拉复位期间保留下载物理通路 |

两颗 DAC 共享原 I2S 帧，分别将本芯片两个 ASP 通道设为左/右相位（0x07/0x0F）。按 CS43131 DS1155F2 Example 5-10、§5.12.1 配置 mono differential。两颗都确认设备 ID、双写配置、增益、音量和软静音；掉电分别等待各自 sticky PDN_DONE。任一控制失败锁定共用 RESET，需重启恢复；禁止继续单边输出。外部时钟直接选择，内部晶体振荡器保持掉电。

耳机增益使用低压档 CLASS_H=0x1C：低增益 HP_OUTPUT=0x00（标称每腿 0.5 Vrms）、高增益 HP_OUTPUT=0x10（标称每腿 1 Vrms）；理想差分满幅约 1/2 Vrms，实际负载、失真及幅度待测。取消 LineOut，旧保存的 LineOut 值回到低增益。BLE/Wi-Fi 手机遥控协议保留 0=低、2=高，旧值 1 明确拒绝；手机端若仍展示三档，需要相应更新 UI。高增益不是针对所有低阻耳机的推荐。

正常启动保持 GPIO1 低电平（原生 USB Serial/JTAG），无需常驻 TinyUSB。设置 > 连接 > USB模式 显示串口/下载，直接进入 TF 卡文件管理即自动安全交接 TF 并拉高 SEL，使用 S31 原生 HS MSC-only。电脑安全弹出、确认写入落盘并删除 LUN 后卸载 TinyUSB，再拉低 SEL 恢复原生串口；无需翻转插头。切换预留 120ms USB 断开窗口，电脑设备/COM 可能重新枚举。使用 esp_tinyusb 3.0.1 原厂 HS/FS MSC-only 描述符（HS Bulk 512B / FS Bulk 64B），编译期禁止 CDC 和其他 USB 类。U 盘模式没有 OTG COM 口；不重定向原生控制台，归还后原生串口恢复。运行期 U 盘遮罩显示实际协商速率 HS 480 Mbps / FS 12 Mbps（未连接显示 USB --），归还日志保留 last_link。MSC FIFO 暂保持 8 KiB，SDMMC 仍为 40MHz/4-bit，先做基准测速再评估 16/32 KiB。路由切换不等于强制 ROM 下载；需要时使用原烧录/BOOT 方式，复位时不要同时按住 GPIO60、GPIO61。

## 编译和实机验收

独立生成配置 `sdkconfig.fakepod_s31_dual_hs_msc`，不覆写旧 BT 配置。确认 `CONFIG_TINYUSB_MSC_ENABLED=y`、`# CONFIG_TINYUSB_CDC_ENABLED is not set` 及 `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`。

```powershell
pio run -e fakepod_s31 -t clean
pio run -e fakepod_s31
python tests/host/test_dual_cs43131.py
python tests/host/test_usb_route_lifecycle.py
```

1. 首次上电不接耳机；串口确认两个地址与 ID 均正确、RESET 共用且故障时为低。
2. 检查 24.576 MHz MCLK 到两颗 DAC；测 BCK/LRCK，并验证 44.1/48/88.2/96/176.4 kHz，192 kHz FLAC 保持原禁用策略。
3. 用左右单声道测试音、差分测量检查左右声道、相位和直流偏置；切勿把平衡的负输出当作地连接接地探头。先用合适的假负载，验证低档、再验证高档的输出电平和切换瞬态，之后才接耳机。
4. 低音量试听：播放、暂停、切歌、采样率切换、增益切换、长按关机无爆音。
5. 验证 GPIO60/61 去抖、按住开机后的首次松键、PWRKEY 短按两档循环以及 K1 长按原行为。验证睡眠计时的用户活动重置、蓝牙接收时实体切歌、蓝牙发射和 BLE 远程控制。
6. 正常开机 GPIO1 低、原生串口可识别且日志连续；进入 TF 管理 GPIO1 高，仅 MSC 磁盘枚举且屏幕显示真实协商速率；电脑安全弹出后 GPIO1 恢复低、原生串口重新枚举及 TF 重新挂载。连续重复 3 次，检查无插拔/重启需求。
7. 记录正常播放时内部 RAM、最大 DMA block、96 kHz FLAC 卡顿/爆音以及退出 USB 后 TinyUSB 内存释放情况。首板前不宣称这些实机结果已通过。

主机模拟测试仅验证驱动寄存器选择、USB 路由/TF 所有权顺序和故障路径，不代替 ESP-IDF 完整编译或实测。
