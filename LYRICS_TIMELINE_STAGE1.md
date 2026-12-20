# Unified lyrics timeline — Stage 1

基线：experiment/cs43131-reference-tuning @ be9b3574434e1a9652a476e021161546bc142008。

## 已实现

- 普通 LRC（多个行时间标记、offset、HTML 实体、UTF-8/UTF-16 BOM/GBK）；方括号逐字 LRC 与尖括号增强型 ESLyric。
- YRC 明文 `[start,duration](start,duration,flag)word`，QRC 明文 `[start,duration]word(start,duration)`。字时刻为绝对毫秒；行内转换为相对时刻。暂不支持加密 QRC、XML 外壳或 KRC。
- 当前歌曲本地候选顺序：同名 .eslrc → .yrc → .qrc → Catalog 现有歌词路径 → 同名 .lrc。候选无法读取/解析时尝试后备；NAS 保留既有外置 locator，不增加 HTTP 探测。无需修改或重新建立曲库。
- 独立行/字时间轴，当前播放位置投影为已经完成的 UTF-8 字节范围、当前字词字节范围、千分比进度；对未知字词末尾不编造时间。明确行长度及后续行起点可供渲染层使用。普通歌词仍按逐行显示。
- 同时间戳最多保留三条不同文本（按文件顺序）。不猜测原文、译文、罗马音语义；通用窗口接口可选择第 0/1/2 个变体，缺失变体回退首条。此阶段未接入语义轨道匹配或显示模式菜单。
- 只加载当前曲目；下一曲读取前在 LyricsTask 释放前曲文档。原有 2 KiB TF 读取与 FLAC 92% QoS 门限保留。文本、转换、索引、字词池专用 PSRAM；字词池不可用、时间轴乱序/重叠时，保留规范化逐行歌词；分组索引分配失败仅保留首条变体。关键歌词缓冲失败不返回给音频任务。
- 文件上限 256 KiB，转换后的 UTF-8 上限 768 KiB，行记录上限 16384、字词记录上限 16384。防止时间戳整数溢出及窗口中 UTF-8 截断半个字符。

## 测试

运行 `python3 tools/diagnostics/test_lyrics_timeline.py`。编译真实 parser、窗口投影函数和 TextEncoding，g++ C++17 + UBSan，模拟 ESP heap。13 个通过场景：逐行/复唱/offset/实体、方括号逐字/往返定位、增强 LRC 空格/行尾标记、YRC 间奏、明文 QRC、同时间变体、负偏移、乱序降级、溢出、UTF-8 截断、分配失败释放、分组索引失败降级、真实 GBK/UTF-16 转换。

## 后续阶段

- 完整匹配原文/翻译/罗马音独立时间轨道及持久化显示模式；无轨道置灰。
- 普通歌词、艺术歌词、磁带、频谱页实际逐字渐进渲染，以及双语布局。现有页面仍显示普通逐行效果。
- FLAC/MP3 内嵌歌词、WAV 内嵌封面和歌词、SRT/ASS 部分解析。
- ESP-IDF/S31 实机完整编译，快速切歌、USB 接管、NAS、96k/24bit 播放、低 PSRAM 下歌词与音频 QoS 验收。主机测试不能代替真机验证。

本阶段不修改音频解码器、I2S DMA、DAC、曲库持久化结构或现有界面布局。
