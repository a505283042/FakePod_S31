# Unified lyrics — Stage 4 SRT / ASS

基线：`feat/unified-lyrics-timeline @ 7f80120edb443caf7d366dab5d04992fab7d5093`。
保留用户修复的 ESP32 int32_t 模板显式类型以及 LVGL 9.2 `misc/lv_area_private.h`。

## 文件与优先级

本地歌曲同名候选依次为：`.eslrc` → `.yrc` → `.qrc` → 曲库已有外置歌词路径 → `.lrc` → `.ass` → `.srt`。
例如 `渡口.flac` 与 `渡口.ass` 放在同一目录；不需要重新建立曲库。已有 LRC 等优先，读取或解析失败尝试后备。NAS 不增加 HTTP 探测；独立翻译/罗马音继续支持现有 LRC sidecar。
共享 UTF-8/BOM、UTF-16 BOM、GBK 检测转换，256KiB 原文件上限、16384 行及 16384 逐字记录上限不变。

## SRT

- 解析 HH:MM:SS,mmm 起止时间、CRLF/LF、多行正文；相邻正文合并为单行，HTML 实体转换，简单 i/b/u/s/font 标记去除，br 转为空格。
- 保留毫秒级真实行结束，不生成伪逐字时间。在第一句之前、间奏空档和最后一句结束后不显示当前歌词。
- 非法时间/倒序/超范围的行跳过，剩余有效条目排序；没有有效行则尝试下一候选。

## ASS

- 只解析 [Events] 中 Format 描述的 Dialogue，Text 必须是最后一个字段；正文保留逗号。忽略 Comment、字体、定位、颜色、特效及矢量绘图等非歌词内容；\N、\n、\h 转为单行空格。
- 支持 `{\k50}`、`{\K50}`、`{\kf50}`、`{\ko50}` 的 500ms 音节时间，实时投影到已有逐字高亮和单行跑马灯。
- 不完整/超出句区间的逐字时间、未实现的 `\kt`、逐字池分配失败，均保留该句文本与行时间。变换参数内的标签不作为卡拉 OK 时间；矢量绘图不作为歌词。
- 这是音乐歌词显示器，不是完整 ASS 视频字幕引擎。重叠事件以最近起点为准，不恢复已被覆盖的较早事件；相同起点的不同正文保留最多三个中性变体。未实现图形样式、动效与多层画面排版。

## 资源隔离

两遍解析复用 LyricsTask，行/正文/可选逐字池仅 PSRAM；不额外创建每句缓存或音频任务。行池/正文分配失败释放所有已分配数据并尝试后备；逐字池失败降级为逐行。原 TF QoS、音频解码及 DAC/I2S 配置保持不变。
普通歌词页、磁带页、频谱页复用现有时间轴渲染；保留已有 191 字节单行窗口边界。未改动曲库数据结构与持久化格式。

## 测试

- `python tools/diagnostics/test_lyrics_timeline.py`：28 组通过（原 21 组 + 新 7 组字幕测试）。
- `python tools/diagnostics/test_lyrics_language_layout.py`：8 组通过。
- `python tools/diagnostics/test_lyrics_marquee.py`：4 组通过。
- `python tools/diagnostics/test_lyrics_marquee_draw.py`：3 组通过，独立模拟 LVGL 9.2 私有 area API 头。

主机编译及 UBSan 测试不代替 ESP32-S31 实际固件编译和真机验证。本阶段未实现内嵌歌词与 WAV 封面；这些仍是后续工作。
