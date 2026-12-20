# Unified lyrics — Stage 5 内嵌歌词与 WAV 封面

基线：`feat/unified-lyrics-timeline @ 96d1c13e2804efcc586359869c7064303548b065`。继续保留用户的 LVGL 9.2 / ESP32 int32_t 编译修复。

## 支持

- FLAC Vorbis Comment：LYRICS、UNSYNCEDLYRICS / UNSYNCED LYRICS、SYNCEDLYRICS / SYNCED LYRICS。
- MP3/WAV ID3v2：USLT/ULT（文本，含内嵌 LRC）及 SYLT/SLT（毫秒时间戳）。支持 Latin-1、UTF-8、UTF-16 BOM/继承端序、UTF-16BE；复用已有 ID3v2.4 frame unsync 标记。ID3v2.2/v2.3 整标签 unsync、压缩/加密/DLI 等由原定位扫描器安全跳过；SYLT 的 MPEG 帧计数时间不转换成假毫秒。
- 外置歌词优先级保持不变；没有有效外置歌词再读当前本地歌的内嵌定位信息。优先选择真正同步的内嵌文档，保留首个可用的普通文本作为后备。
- 内嵌文本若含有效 LRC/YRC/QRC 等现有时间戳，走原有逐行/逐字渲染。纯文本明确标注“未同步”，普通歌词页按五行手动翻页，长句按保守的字符宽度拆成阅读行；磁带和频谱不伪造同步歌词。
- SYLT 有明确换行时，以真实音节时间分组，词结束由下一时间戳确定；没有换行信号时每个有效时间项独立显示。无法得到的末词结束不编造。
- WAV：标准 RIFF/WAVE 的 `id3 ` / `ID3 ` chunk 支持 USLT/SYLT 和 APIC/PIC，JPEG/PNG 封面优先 front cover，再使用目录封面、默认封面。支持标签在 PCM 数据前或后的情况，处理奇数 chunk padding。RF64、非标准 WAV 标签、LIST/INFO 内自定义歌词、ID3v1 歌词、APE Lyrics、NAS 内嵌歌词不在本阶段。

## 读盘与旧曲库

FLAC/MP3 已有定位信息直接使用；WAV 增加 RIFF ID3 定位扫描，2KiB 增量读正文，核对 offset/size 和实际文件范围，切歌或 USB 接管沿用原取消机制。原有 256KiB 单标签、16384 行/字记录及 2MiB 压缩封面限制保留。歌词及封面正文只在使用时读入 PSRAM，分配不足或解析错误不阻断播放。无需新音频任务。

WAV 只新增 Metadata/Artwork 扫描，不增加 WAV 技术探测或修改 decoder。旧 V2 Catalog 不失效：下一次正常增量扫描时，缺少 Metadata 扫描标志的 WAV 自动补扫一次，再由既有原子提交机制保存；基础建库模式仍不做深度读盘。已标记为扫描但缺失定位信息的条目（例如旧格式未识别、此前内存不足）可能需要主动刷新/完整重建。未修改磁盘结构或数值枚举；WAV APIC 沿用历史 Mp3Apic=1 物理 ID3 locator。回退此前的固件时，其旧校验器可能拒绝含 WAV APIC 的 V2 索引，需使用旧缓存或重新建库。

## 验证

- `test_lyrics_timeline.py`：32 组（增加 4 组内嵌歌词/编码/SYLT/纯文本及失败测试）。
- `test_lyrics_language_layout.py`：8 组。
- `test_lyrics_marquee.py`：4 组。
- `test_lyrics_marquee_draw.py`：3 组。
- `test_wav_embedded_metadata.py`：9 组，编译实际 WAV/FLAC 元数据、APIC 和 RIFF walker；覆盖 JPEG/PNG、PCM 跳过、错误长度、大封面、内存不足。
- `test_lyrics_range.py`：2 组，实际 2KiB 范围读取和取消释放。
- `test_media_library_recovery.py`：11 组（9 组原建库恢复 + 旧 WAV 索引模拟与自动补扫、持久化回读）。

共 69 组主机测试通过；其中使用真实代码和 ESP/LVGL mock，不代表目标固件已完整编译或真机已经过音频压力测试。实机重点：WAV 尾部 ID3 的 TF seek 延迟、快速切歌、USB、同时显示内嵌大封面和 96k/24bit 播放水位，无封面/OOM 回退。现有同步歌词快照 191 UTF-8 字节边界仍保留。
