# Axera 视频流水线

`ax630c.so` 从 `open_vin_capture` 读取 YUYV，优先把已出队的 capture DMA 缓冲区导入 VC8000E；导入失败才复制到编码器帧缓冲。Core 使用绑定编码器接口读取 H.264 或 H.265 AU。

## NanoKVM Go AX620Q

Go 按 AArch32 单独构建为 `ax620q.so`，共享 VIN、VCMD、TDP 和编码实现，
桥片状态及 EDID 使用 `/proc/lt7911_info`。不读取 Pro 专用的
`hdmi_rx_status`。VCMD 的 native 指针及物理地址字段必须跟随内核的
`size_t` 宽度，command-pool 参数在 ARM32 为 44 字节、ARM64 为 72 字节。

Go 描述符和后端格式表均提供 1080p60、720p60；采集与截图尺寸上限为
1920×1080。采集最多四个 YUYV 缓冲，匹配 Go 32 MiB capture carveout。
编码帧池另占 88 MiB，VCMD command/status 池占 8 MiB，合计保持原厂
128 MiB 媒体边界。上述为实现预算，尚无 Go 实机性能验收结果。

LT7911EXC 的 EDID 支持 128–512 字节，长度须与扩展块数完全一致，且各块
校验和有效；读取使用内核缓存，不触发 Flash 访问或桥片复位。永久写入仅
对 EXC 开放，LT7911D 不宣称写入能力，也不套用 LT6911UXC Shadow 协议。
EXC 内核 writer 保留并校验 EDID 所在整个 64 KiB 擦除块的其他内容；安装和
启动不自动写入 EDID。寄存器移植参考 Sipeed kernel
`f0c18b62e4c4aca3638ca55bc0f359f9e724254f`，Flash 写入仍需 Go 实机验收。
原厂 `/proc/ax_proc/mipi_rx/attr` 报告四条数据 lane 为 `[0,1,3,4]`、
clock lane 为 `[2,5]`，与新设备树的 clock lane 2 及 data lanes 0/1/3/4
一致；这确认了原厂运行配置，新驱动实际采集仍待验收。
`make build/go-edid-test` 覆盖所有支持长度、截断读取、
I/O 错误和 D 型号拒写；原 Pro `build/edid-test` 继续独立回归。

## LT6911 型号与诊断

Pro 的 `lt6911` 内核驱动通过实际寄存器 ID 区分芯片，旧
`lontium,lt6911uxc` 设备树绑定和 `CONFIG_LT6911UXC` 配置继续兼容；
新模块名为 `lt6911.ko`，配置为 `CONFIG_LT6911`，运行时驱动名仍为
`lt6911-manage`。不能由 Pro/Desk 板型推断采集桥片一定为 UXC。

| 型号 | ID 页与值 | 状态／时序 | EDID／板型字符串 |
| --- | --- | --- | --- |
| UXC | 81:00–02 = 17 04 83 | 保留既有实现 | 永久 EDID 写 Flash；临时 EDID 使用 Shadow RAM＋HPD；板型字符串为独立 Flash 操作 |
| C | A0:00–01 = 16 05 | D2 测量、C2 CSI 尺寸、D1 采样率 | 0x18000 EDID 读写；保留周边数据，板型字符串不可写 |
| D | E0:80–83 = 25 10 23 01 | E0 尺寸、总时序、半像素时钟及采样率 | 独立 E0/E1 Flash 序列，保留并校验板型字符串 |

移植依据是 Sipeed SDK `lt6911_manage.c/.h` v0.0.32，固定版本
[`fd3114bfd3f984b5570fa8a5a564f1770cb8f751`](https://github.com/sipeed/maix_ax620e_sdk_kernel/tree/fd3114bfd3f984b5570fa8a5a564f1770cb8f751/linux/linux-4.19.125/drivers/misc)。
C 在该 SDK 中没有帧率测量实现，驱动报告 0，后端沿用暂定 60 FPS；
这不表示已测得真实输入帧率。C/D 缺少可靠的 HDCP 检测时报告 unknown。
UXC、C、D 分开处理寄存器和中断极性，未知 ID 不得放行或执行 Flash 操作。

`/proc/lt6911_info/chip_id` 返回实际探测型号；EDID ABI 同样读取这一缓存，
不硬编码 UXC。机型初始化将 `/run/onekvm/lt6911_info` 链接到该目录，
与 SG2002 的只读诊断缓存使用同一查询路径。驱动探测失败时 `/proc` 目录
不存在，ADB 本身不隐藏该接口。C 的默认 EDID 初始化保留原厂 EDID，
不会因此阻止 Core 启动；缺少驱动接口及未知芯片仍应明确报错。

C 的手动 EDID 管理复用已维护的 MMF C 协议，只有缓存中存在有效的
双块 EDID 或全 FF 空槽位才公开写入能力。内核写前双读上部 64 KiB，要求
0x10000–0x17fff 全为擦除态且原 EDID 有效或为全 FF 空槽位；写入后比对整个上部区域。
这覆盖模拟的 4 KiB／64 KiB 定址擦除范围，周边数据保存在 RAM 中再写回，
不提供断电恢复保证。Pro C 的实际擦除范围仍待实测，因此安装及恢复出厂
不自动写 C 的 EDID。C 的 MCU 固件和板型字符串不使用 UXC/D 写入序列。

### EDID 读取与桥片上电

`/proc/lt6911_info/edid` 的读取会访问 Flash 并复位桥片，不能把它当作纯缓存接口。
LT6911D 在 100 kHz I²C 下单次读取可超过 500 ms：缓存有效期应从读取及复位完成后
开始计算，不能使用事务开始时间。零长度和已经到达 256 字节 EOF 的读取必须直接
返回，避免 `cat` 的 EOF 检查再次访问或复位硬件；完整数据仍通过用户缓冲区返回。

原厂 NanoKVM-Pro 的 `GetEdid` 查询使用 `/edid_snapshot`，只有应用设置才写
`/edid`。按当前要求，Pro 初始化直接从 `/edid` 单次读取 256 字节 Flash 数据，
不使用快照，也不在脚本中操作 `power` 或提供上电回退。读取错误或短读应停止
初始化，不写入 EDID 或成功标记；驱动内的上电稳定等待仍属于正常硬件访问流程。

驱动所有隐式上电路径都应在持有 `chip_lock` 时等待桥片稳定，而不能仅由
`/proc/.../power` 的显式写入提供等待。实机 D 上，关闭桥片后立即通过 EDID 读路径
唤醒可复现 I²C `-121`，显式上电并等待后可返回相同的完整 EDID。此现象不能通过
修改设备树的 compatible 字符串解决；家族驱动仍按实际寄存器 ID 选择 D 协议。
EOF、慢读取缓存、上电等待及失败恢复的源码回归见 `make test-lt6911`；模拟测试
通过不代表修改后的内核已经在 D 设备上完成启动或采集验收。

## 编码格式

后端 ABI 和设备描述同时声明 `auto`、`h264`、`h265`。后端独立打开 `auto` 时选择 H.264；网页在自动模式建立连接时提交浏览器已验证的编码偏好，由 Core 在首个视频会话注册前选择 H.265 或 H.264，持久配置仍为 `auto`。H.265 使用 VC8000E 的 HEVC Main、8-bit 4:2:0 硬件编码路径，不在 CPU 上做视频软件编码。创建、重置、编码器查询及每个输出包都必须使用实际选中的格式，不能只开放配置选项。

H.264/H.265 均使用 `ENC_RC_FIXQP` 寄存器程序，由帧级控制器根据实际出包大小
在 QP 范围内调节。`initial_qp` 只设初始值；当前寄存器表支持 QP 16–51，
配置范围与其取交集。自动目标按像素数、帧率和 `quality_factor` 缩放，
1080p60、画质 0.5 对应 5 Mbps；显式 `bitrate_kbps` 覆盖自动目标。
设备描述声明可设上限为 100–50000 kbps、步进 100 kbps，供配置接口与网页使用。
QP 到达上限时码率仍可能超过目标，不通过丢帧或输出填充保证固定码率。
PPS 保持初始 QP，硬件通过 slice QP delta 表达逐帧变化。反馈只计入成功的完整 AU，
质量调整从下一帧生效；尺寸重建重新初始化控制器。

HEVC 参数集由 `third_party/vcenc-ewl/vcenc_hevc_header.h` 生成，来源和许可见该目录的 `UPSTREAM.md`。每个 H.265 IDR 前补齐 VPS/SPS/PPS（NAL 32/33/34），接 IDR NAL 19；普通 P 帧为 NAL 1。编码器不输出 B 帧，参数集声明无重排。尺寸按最小编码块对齐并用 conformance window 裁回实际画幅，level 按图像尺寸及当前有效输出帧率选择。

切换格式时强制生成新的 IDR；实时画面、输出缩放和无信号占位共用选中的编码路径。浏览器能否播放还取决于当前传输协议下的 HEVC 解码能力；自动模式优先使用已通过 WebRTC／WebSocket 探测的 H.265，不支持时回落 H.264。有视频会话占用共享编码器时，后来的连接沿用当前编码，不能覆盖主会话或扩展的编码选择。

HDMI 桥片采集的 YUYV 为 BT.709：Pro 的 LT6911 输出有限范围，Go 的 LT7911D 输出全范围（实测同一画面 Y 为 14–235 与 0–255）。H.264 SPS 与 HEVC SPS 的 VUI 均显式声明 `video_full_range_flag`、色域／传递函数／矩阵 `1/1/1`，且不随输出缩放尺寸改成 BT.601。范围取 Core 的 `video.color_range`（采集源配置追加的 `color_range`，特性位 `SOURCE_COLOR_RANGE`）：自动按桥片（`AX_BRIDGE_FULL_RANGE`）标注，有限／全范围按用户选择标注；只改标记，不转换实时像素，`encoder_color_info` 返回实际写入的范围。上游 HEVC 头的全范围 `5/1/5` 与实际像素不符，H.264 缺省色彩标记也依赖解码器猜测，标记与像素不一致会使画面发灰或过艳并截断暗部、高光。无信号占位仍使用原有有限范围资源，其 IDR 始终标注有限范围。

## 输入与输出分辨率

`video.resolution=0` 跟随实际 HDMI 信号与 V4L2 返回的采集尺寸；输入尺寸变化时重新绑定采集和编码缓冲，从新尺寸的 IDR 恢复输出。判断是否自适应须比较桥片时序、采集尺寸和浏览器解码尺寸。Windows 的桌面分辨率可以低于活动信号分辨率：桌面 1080p、活动信号 4K30 时，设备正确接收并编码 4K30，不能仅依据桌面尺寸判断设备放大了画面。

## 输出帧率与采集积压

Pro 的采集侧最高支持 3840×2160、30 FPS，默认 EDID 首选 1080p60，并保留可选 4K30 模式；环回由独立芯片处理。
应分别核对采集桥片输入时序、VIN 完整帧和编码实际帧率，不把环回刷新率
直接用作采集目标。当前旁路已在 4K30 输入下验证完整画面和实际 30 FPS。

Pro 的独立 `1080p120` EDID 预设声明 1920×1080、120 Hz（CTA VIC 63，
297 MHz）；高刷新率输入与串流目标帧率分开。该模式已验证实际 HDMI 120 Hz
输入及 H.264 / WebRTC 60 FPS 输出，编码前按配置限帧。默认 EDID 仍首选
1080p60；连接环出显示器时，公共模式列表还取决于显示器自身的能力。

AX630C SDK 的 `AX_VIN_PIPE_ATTR_T.tFrameRateCtrl` 在 PIPE 开始、IFE 处理前
实现软件降帧；DEV 层帧控要求离线模式，而 AX630C DEV 仅支持在线模式。
编码限帧以 VIN 已能交付完整帧为前提；仅改变编码目标或 WDMA 缓冲提交，
不能替代对接收格式及 PIPE 调度的核对。当前 V4L2 旁路未接入 SDK 的 PIPE 帧控。

编码配置的帧率与桥片输入帧率分别保存，重新绑定 HDMI 不覆盖用户配置。
输入帧率高于配置时，在编码前用单调时钟控制输出节奏；等待期间释放 VIN 锁，
停止／重配可由 eventfd 立即唤醒。原生帧率直接沿用 VIN 的采集节奏，不叠加
第二个限帧时钟。桥片的整数测量值接近标准视频帧率时，按名义帧率计算媒体时长，
避免把 59.94/60 Hz 的整数计数 59 当作精确的 59 FPS。

`video.fps=0` 表示自动：按 VIN 的实际输入节奏输出，不额外套用 60 FPS
软件上限；正数继续作为编码前限帧上限。码率控制、packet duration、AVC level
及 HEVC level/VUI timing 使用当前有效输出帧率。1080p120 输入可以实际编码
120 FPS；此前 60 FPS 验证使用了手动 60 的目标，不代表芯片在该尺寸只能编码
60 FPS。自动帧率不能替代 VIN 接收完整帧，4K 模式仍采用已支持的 4K30 输入。

主采集每次获得一张帧后，非阻塞出队已完成的其余原始帧，保留最新一张再送入
缩放与编码；单次最多处理一整个采集池，不无限追逐新帧。旧帧在编码前归还，
不丢弃已编码的 H.264/H.265 参考帧，也不回收预览工作线程仍借用的缓冲。
低于 15 FPS 时，主采集线程在限帧等待中继续按需产生 RGB 预览及截图，辅助帧
不启动 VENC，避免低帧率直播拖慢小屏和截图。

通过 packet 的可选 `duration_ns` 尾字段报告限帧后的标称时长；无信号占位最高
5 FPS，并服从更低的用户配置。写入前核对调用方结构长度，旧 Core 的基础 packet
保持兼容。此字段不改变编码完成时间 `pts_ns` 的测量边界。

## 编码流色彩信息 ABI

后端声明 `ENCODER_COLOR_INFO`，通过表尾 `encoder_color_info` 返回实际编码流的
色深与范围。当前 VC8000E 的 H.264 Main 和 HEVC Main 都输出 8-bit、有限范围
BT.709；查询值与 SPS/VUI 生成器共用配置常量，不从 HDMI 输入位深或 EDID 推断。
首个带参数集的 IDR 成功发布后才缓存结果。初始化、编码器重置、帧缓冲重建和
解绑时清空缓存；无信号占位也经过同一编码路径。查询只读原子缓存，并验证
调用方结构长度，不访问硬件、取帧或等待编码。

## 编码到收帧

绑定 H.264/H.265 路径声明 `BOUND_ENCODED_TIME`，在 VCMD 编码完成等待返回后，
立即为该 AU 记录 `CLOCK_MONOTONIC` 纳秒时间，随 `packet.pts_ns` 交给 Core。
实时、缩放和无信号占位均使用同一测量边界，不使用按帧序号生成的合成 PTS。
测量涵盖随后参数集封装、复制、Core 排队、打包、加密及网络收帧；不代表硬件
中断的精确发生时刻。浏览器按实际 RTP 时间戳匹配完整帧收包时间，校时估算、
误差与缺失数据语义见 [`Core WebRTC 延迟规范`](../../../onekvm-core/docs/webrtc-low-latency.md#编码到收帧)。

## 码流包移交

VC8000E 输出区是 write-combine 映射，CPU 读取不经缓存（约 47 MB/s）。后端实现
`encoder_take_packet`／`encoder_free_taken_packet`：每个 AU 一次拷入可复用的堆缓冲
（最多缓存 8 个）后交给 Core，Core 不再逐帧分配再拷贝一次。Pro Desk 实测 1080p 平均包
约 6.8 KB、复制约 147 µs，IDR 最大约 5.4 ms；Core 单核 CPU 与原路径在误差内一致，
收益只是少一次逐帧堆分配。进一步降低读取成本需要可缓存映射加显式 `dma_sync`（内核改动）。
设置 `ONEKVM_AX_STATS=1` 时每 600 个包输出复制耗时及“因无法原位编码而整帧复制”的计数，
正常应为 0。

## 采集延迟上报

`capture_ns` 为一帧填充时间（实时输入帧率的一个周期）加该帧 VIN 完成时间戳到
DQBUF 返回的间隔，时间戳需带 `V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC`，否则只报一帧
周期。不再使用 `poll()` 等待下一帧的空闲时间，否则编码越慢显示的采集延迟越小。

## 采集与编码调度诊断

`onekvm-video-ax630c-diag` 提供 `ax630c-schedule-trace.so`，只在开发测试中通过
`LD_PRELOAD` 挂到现有 Core 进程；不创建采集或编码消费者，不改变帧队列。
它按线程关联最近一张带单调时间戳的 VIN 帧和后续 VCMD 提交／等待，输出
`ax-schedule:` 日志，单位均为微秒：

| 字段 | 测量边界 |
| --- | --- |
| `age_us` | VIN 帧完成时间戳到成功 DQBUF 返回 |
| `submit_us` | 最近一次成功 DQBUF 返回到进入 LINK_RUN ioctl |
| `prepare_us` | 进入 RESERVE ioctl 到进入 LINK_RUN ioctl，包含命令准备和 DMA 写入 |
| `wait_us` | WAIT ioctl 的调用耗时，包含硬件等待和线程唤醒 |
| `complete_us` | VIN 帧完成时间戳到 WAIT ioctl 返回 |

诊断必须有实际编码消费者；登录、状态查询和仅小屏预览不足以触发编码。
无信号占位没有新的 VIN 帧时间戳，不输出伪造的采集样本。VIN 时间戳来自驱动
完成帧时的 `ktime_get_ns()`，不包含此前的 HDMI 扫描、桥片和 DMA 写帧时间。
这些字段也不包含 Core 出包、网络、解码或最终显示，不能当作端到端延迟。
`prepare_us` 与 `submit_us` 可能重叠，不直接相加。

在测试窗口内给 `onekvm.service` 添加临时运行时 drop-in，设置：

```ini
[Service]
Environment=LD_PRELOAD=/usr/libexec/onekvm/ax630c-schedule-trace.so
```

执行 `systemctl daemon-reload` 并重启 `onekvm.service` 后采样日志；结束后移除
本次 drop-in，再执行相同的 reload／restart 撤销插桩。启用前核对是否已有
`LD_PRELOAD` 设置，不能覆盖其他诊断任务。插桩自身增加计时和日志开销，比较时
两侧应使用相同插桩、输入模式、编码、码率和消费者，并用回退对照区分时序收益
与负载波动。不把缩短 `poll()` 等待或移走少量 CPU 工作直接当作画面延迟降低。

## HTTP JPEG 截图

后端声明 `SOURCE_SNAPSHOT`，供 `GET /api/stream` 的 `Accept: image/jpeg`
请求使用。有编码消费者时，截图等待主编码路径的下一张 VIN 帧，借用现有预览
工作线程和同一个 DMA 缓冲，不另开采集设备、不解码 H.264/H.265，也不改变
直播配置。TDP 将该帧缩放、转换为可缓存 RGB565；编码器与工作线程均完成后，
由 VIN 所有者归还缓冲。JPEG 直接读取 TDP 的可缓存输出映射，压缩完成后
归还该输出，不复制整张 RGB 图像，也不持有 VIN 锁或采集缓冲。

仅有显示消费者时，在 VIN 锁内共用现有采集队列；没有采集会话时临时启动 VIN，
取得一帧后归还并停止临时采集，再释放锁，避免临时清理关闭后来启动的直播。
默认尺寸与配置的视频输出一致，显式尺寸通过 TDP 完成，不采用预览的等比留黑。
实时转换失败不回退 CPU 色彩转换。JPEG 使用 libjpeg-turbo 单次软件压缩，
与 H.264/H.265 硬件编码独立；输出受调用方容量限制，不能写出缓冲边界。

截图单请求执行，不排队；等待最多一秒。取消通过请求代次隔离，不能把旧任务
交给后来的请求；无新帧或 HDMI 无信号时返回不可用，不重复上一张截图。
HTTP 层沿用现有的 503 与 `snapshot unavailable` 响应及私有、不缓存策略。

## 固定内存与加速边界

VIN 的八个采集缓冲和 VC8000E 帧缓冲均按几何信息分配，正常取帧不分配原始帧。
原生尺寸优先直接提交 VIN DMA 地址；DMA 导入失败或步长不匹配时，持有 VIN
期间只复制一次到编码器固定输入区，随后归还 VIN，再等待编码完成。不能先复制
到临时堆缓冲，再复制到 DMA 输入区；短帧或不足的行步长直接返回错误。

码流直接写入编码器 floorplan 已有的输出区，保留 256 字节前置空间以拼接
H.264 SPS/PPS 或 HEVC VPS/SPS/PPS。该区域的大小覆盖 headroom 和硬件最大
码流长度；不另分配 DMA AU 环，不按码流长度增长堆缓冲。后端只借出当前一包，
有效期到下一次 encoder 调用，不能作为可转移所有权的 AU 暴露。Core 当前绑定
路径会复制该包供异步消费者持有，因此慢客户端不占用编码器固定输出区。这是
后端内存复用，不代表 Core 到网络发送全程没有复制或堆分配。

截图独立复用 TDP 输出映射；单请求 gate 覆盖硬件转换、JPEG 编码及输出归还，
取消和代次检查仍保护异步 worker。仅在输入／输出几何或色彩配置改变时重建
转换队列。JPEG compressor 和最大 4096 像素的 RGB888 行缓冲按 source 复用，
AArch64 用 NEON 批量展开 RGB565，并处理未对齐输入和不足八像素的行尾；其他
架构保留等价标量实现。libjpeg-turbo 的压缩计算使用其现有 SIMD 路径，内部
image pool 仍会按次申请／释放，不能据此宣称整个截图请求零分配。

H.264/H.265 已由 VC8000E 编码，RGB 转换／缩放已由 TDP 完成。TDP V4L2 的 CAPTURE
队列输出 RGB565（色彩转换，供预览与截图）或 YUYV（仅缩放，写端格式码 `0x13`、
关闭色彩转换，保留源的有限范围 BT.709）。`video.resolution` 与输入不同时，
后端把已出队的 VIN DMA-BUF 交给 TDP，输出缓冲为物理连续的一致性内存，导入
VC8000E 后原位编码，CPU 不读 VIN 映射；VIN 缓冲在 TDP 完成后立即归还。
TDP 不可用（模块缺失、旧模块无 YUYV 输出、导入失败或输出步长不是 `宽×2`）时，
编码器记录一次日志并退回 CPU 缩放，下次重绑再试。CPU 缩放仍是整行读入
可缓存行缓冲后取像素：VIN 映射不可缓存，逐像素读取 1080p→720p 实测约 80 ms/帧，
整行读取约 40 ms/帧。不能直接把 RGB565 送入 YUYV 编码通道；硬件 JPEG 仍需要
对应驱动及标准用户态接口。原生 1080p 输入／输出不走缩放。

TDP 数据通路由 `clk_mm_glb_sel`（MM 全局时钟）驱动，启动默认 24 MHz，
吞吐被限制在约 94 Mpix/s（1080p 约 22 ms/帧），与 `clk_tdp_src_sel` 无关。
`ax630c_tdp` 的 `mm_rate` 参数（默认 500 MHz，0 保持默认）将其提高，
1080p→720p 降到约 7 ms/帧。DT 未引用该时钟，驱动通过时钟提供者按兼容串查找。
寄存器依据来自原厂 `ax_tdp.ko`／`ax_ivps.ko` 的反汇编
（读端与写端共用 `fmt & 0x1f` 码；YUYV `0x13`、NV12 `0x0a`、RGB565 `8`），
输出像素与输入色条逐值一致。

## 本地 RGB 显示

`source_display` 通过 TDP 硬件从 YUYV 采集缓冲生成 640×360 RGB565，小屏通过 `video=display` 的共享内存环读取，不经过 JPEG 或 H.264 解码。有编码消费者时共享同一 VIN 帧，独立生成 RGB 缓存；仅有小屏消费者时直接出队 VIN 缓冲，跳过已完成的旧帧，转换最新画面后归还缓冲。Core 的 display-only 需求只保持采集绑定，不调用编码器读包，后端不能依赖编码路径产生 RGB。画面等比缩放、空余区域留黑；进入无信号模式时预先转换同一份已批准的占位源图，后续 RGB 请求可独立读取。

后端声明 `SOURCE_DISPLAY_CACHE_ONLY`；Core 在主编码消费者存在时传入
`DISPLAY_REQUEST_CACHE_ONLY`。该模式下缓存暂时没有新帧也只等待，不能自行出队、
丢弃 VIN 缓冲或执行停帧恢复。显示独占采集时继续保留直接出队和恢复路径。
主视频线程取得 source 地址不等待预览调用，避免 15 FPS 小屏的等待节奏串行化
主会话每帧的绑定检查。有编码消费者时，独立工作线程转换 RGB，最多借用一个 VIN
缓冲，不堆积预览任务；编码线程继续使用其余缓冲。只有编码和预览都完成后才归还
同一 DMA 缓冲。工作线程不获取 VIN 锁，不执行 QBUF；编码线程统一回收已完成的
预览借用。停流和模式重建在保持 VIN 锁的同时等候转换结束，再释放映射和 DMA 导入。

显示缓存使用独立锁及单调时钟条件变量；有编码会话时，读取缓存完全不获取 VIN 锁，避免排在主编码器等待采集之后。直接出队与模式切换、编码共用 VIN 锁，单次采集轮询最多 50 ms，其余等待释放 VIN 锁。只有最近两秒内有显示请求时才转换实时帧，最多 15 fps；关闭小屏串流后沿用 Core 的消费者需求机制释放采集与编码资源。显示等待最多一秒，返回 timeout 时客户端保留上一帧；重新连接仍请求 RGB，不永久回退编码流。

实时 RGB 使用 `VIDIOC_EXPBUF` 导出当前 VIN 缓冲，再通过 root-only
`/dev/onekvm-vproc`（动态 `/dev/videoX` 的稳定别名）的标准 V4L2 mem2mem
OUTPUT 队列提交 DMA-BUF；输入不经过 CPU 拷贝或逐像素转换。
TDP 同时完成缩放和有限范围 BT.709 到 RGB565 的转换。CSC 输入 Y offset 为 16，
去除有限范围黑位；缩放的 Q10 初始采样位置按 `(step - 1024) >> 1` 计算，
纵、横方向独立设置，放大时保留负相位，不能固定为 3:1 缩小的相位。
输出由驱动分配为可缓存 DMA pages，任务两端显式同步 DMA/CPU 所有权，
用户态在 CAPTURE 队列使用可复用的 MMAP 缓冲，DQBUF 后只读映射并复制
缩小的 RGB 图像到显示缓存。禁止把 coherent VIN
映射或不可缓存 RGB 映射当作普通内存逐像素访问。

TDP 驱动限制尺寸、步长、DMA 范围和任务等待时间，并串行提交硬件任务。
默认等待 100 ms；收到完成中断后仍须确认 AXI 写事务排空，再发布缓冲或调度
下一任务。异常时先关闭并排空 AXI，再复位 TDP 私有时钟域，不复位
共享 CDMA、VIN 或编码器。无法确认 DMA 停止时隔离设备，保留缓冲及供电到
重启，避免释放仍被硬件访问的内存。硬件失败时保留上一帧并限频记录错误，
实时画面不回退 CPU 转换。静态无信号素材沿用已有的 CPU 转换路径。
最后一项任务完成后空闲一秒，TDP 通过 runtime PM 关钟。
模块卸载先等待任务结束并禁用 runtime PM，只在设备仍 active 时关闭时钟；
不能在 remove 中留下额外的 PM 引用。平台设备跨模块重载保留该引用计数，
不平衡会使后续加载的驱动永久无法自动休眠。

`onekvm-video-ax630c-diag` 包提供 `ax630c-tdp-test`，使用标准 V4L2 分配、
导出和导入 DMA-BUF，检查 YUYV/NV12、BT.601/709、完整／有限范围、裁剪、
缩放、缓冲复用与带未完成任务的关闭。测试只在准备阶段填充输入色条，热循环
不复制输入；其不受帧率限制的进程 CPU 时间仍不能代替实际预览 CPU 测量。
测试的 CPU 填充输入使用 coherent MMAP：此内核的 vb2-dma-contig 导出缓冲
没有实现 DMA-BUF CPU access 同步，不能只靠 `DMA_BUF_IOCTL_SYNC` 刷新未入队
的 non-coherent 测试页。实际 VIN/VDEC 输入由硬件写入，并在生产者出队后借用。
回归测试还须超过输入附件缓存上限，反复用新 DMA-BUF 替换同一 vb2 槽；
驱动的 `buf_cleanup` 释放引用后必须清空指针，因为换槽时 vb2_buffer 本身仍会复用。

通用用户态实现位于 `onekvm-generic-v4l2/src/v4l2_transform.c`。它使用
`VIDIOC_S_FMT`、`VIDIOC_S_SELECTION`、OUTPUT DMABUF 和 CAPTURE MMAP，
不包含 AX630C 寄存器或私有 ioctl。每实例最多持有一个任务或输出帧，固定上限
的输入槽按 DMA-BUF 身份复用附件，输出只分配、映射一次。`receive(0)` 不等待；
关闭时先 STREAMOFF 完成 DMA，再释放输入引用。平台可用相同设备别名接入其他
标准 V4L2 转换驱动；目前实机验证范围为 Pro Desk。

仅小屏采集连续 300 ms 没有 VIN 帧时，若桥片仍发布与当前采集一致的稳定尺寸，重建 DMA 队列并重新导入编码器缓冲。失锁或几何变化期间等待绑定流程处理，不反复重开旧尺寸。这与编码读取路径的停帧恢复对应，避免低分辨率切换后只有 RGB 消费者时永久停帧。

## 本地媒体解码

Pro 的 Hantro G1 使用主线 Hantro 驱动框架，AX630C 适配只负责设备识别、
时钟和私有 VDEC 复位。对用户态提供标准 V4L2 Stateless H.264 mem2mem：
OUTPUT 为 H264_SLICE，CAPTURE 为 NV12，通过 Media Request 提交标准
SPS/PPS、参考帧和解码参数。`/dev/onekvm-vdec`、`/dev/onekvm-vdec-media`
分别是对应 `/dev/videoX`、`/dev/mediaX` 的稳定别名；不固定动态编号，
也不提供私有寄存器 ioctl。

`ax630c.so` 提供通用的独立 [VDEC ABI](../../../onekvm-core/docs/vdec-backend-abi-v1.md)
复用 GStreamer `h264parse` 传递 SPS VUI 色彩信息，再由 `v4l2slh264dec`
驱动硬件解码和管理 DPB/B 帧重排。裸 appsrc 的 caps 没有色彩信息时，
SD 尺寸的 BT.709 视频会被默认按 BT.601 解释，因此不能省略上游解析器。输入使用
固定上限的缓冲池；输出借用驱动映射并显式声明支持 stride/crop metadata，
避免 appsink 要求紧密排列而触发额外整帧复制。PTS 和调用方 tag 随原始
codec frame 的 metadata 一起重排，不以可能重复的 PTS 查找身份。

解码核心输出仍为 NV12。VDEC ABI 同时提供 NV12 和 RGB565：选择 RGB565 时，
适配器将 GStreamer V4L2 capture 的 DMA-BUF 直接交给上述 V4L2 转换设备，
保留解码器的 stride、填充高度、可见 crop 和实际 BT.601/709／色彩范围。
转换完成前保留原始 GstSample，避免 DPB 提前复用；输出帧释放后才回收 RGB
缓冲。非阻塞接收可跨调用等待转换，不丢失 PTS/tag。小屏按 ABI 能力优先选择
RGB565，复用紧密排列的目标数组，合成器直接读取 RGB565，不再逐像素做 CSC。
此处 RGB 是硬件后处理输出，不代表 Hantro 解码核心原生输出 RGB。硬件转换失败
直接返回错误，不回退软件色彩转换。

支持标准缓存提示的队列使用 `V4L2_MEMORY_FLAG_NON_COHERENT` 申请可缓存
映射，CPU/DMA 所有权同步由 videobuf2 管理；不支持时沿用驱动原有映射。
API 表查询不打开设备。只有实际解码需求才创建会话，硬件错误直接返回，
不选择软件解码器，不复位 VIN/VENC/CDMA。此接口也为其他平台预留；
当前适配和实机验收范围仅为 Pro Desk；ABI 的能力表、像素格式和帧生命周期不绑定 AX630C，其他平台可提供同一入口并由消费者按能力选择输出。

这些队列仍然是 DMA 缓冲区，V4L2 并不会因为用户态使用 MMAP 就退回 CPU
拷贝。Linux 6.18 的 `dma_alloc_noncontiguous()` 对非一致缓存路径不接受
`DMA_ATTR_NO_KERNEL_MAPPING`；AX630C Hantro 队列只保留
`DMA_ATTR_ALLOC_SINGLE_PAGES`，并交由 videobuf2 完成 CPU／设备所有权同步。
因此分配失败应作为驱动属性组合错误处理，不能通过切换软件解码器掩盖。

## 按需采集与空闲时钟

沿用 Core 的消费者需求判断：网页、VNC/RTSP、录制或其他实际取帧需求结束后解绑视频源。创建编码器只保存配置；绑定时才打开 `/dev/es_venc`、映射命令池并申请帧缓冲。解绑依次停止采集、释放 DMA 导入及编码缓冲、解除映射、关闭编码设备；再次绑定从新 IDR 开始。

`open_vin_capture` 在 STREAMON 前取得 runtime PM 引用，STREAMOFF 停止 SIF/WDMA/CSI 并排空中断和 AXI 请求。空闲 1 秒后关闭 ISP 内部 gates 及 VI/ISP_MM 公共时钟；AXI 仍忙时拒绝关钟。快速重开即使取消了 autosuspend，也要重新放行 AXI。恢复只开时钟并恢复请求，不重复全局 reset 扫描。CSI 停流继续关闭 D-PHY 和自身时钟；空闲状态查询只返回缓存计数，不读已关钟的寄存器。

VCMD 同时持有文件生命周期和命令引用，覆盖 ioctl、映射及最终关闭的 abort/寄存器访问，最后关闭后空闲 1 秒再关 VENC 时钟。关闭异常且 DMA 未确认停止时保留供电。可选的 `ax630c_venc_v4l2` 在 OUTPUT STREAMON 时以内核客户端身份打开同一 VCMD 文件接口，STREAMOFF 时关闭，引用与时钟规则相同；它与 Core 按命令缓冲交替使用编码器，不共享码控或帧缓冲。诊断用 JENC/VDEC 驱动只在读取寄存器或改频率时唤醒，并在空闲 1 秒后关钟。所有模块保留 reset 状态，不逐帧切换时钟。

HDMI 输入经 LT86102UXE 分配到 HDMI OUT 和 LT6911UXC 采集桥。空闲策略只管理 SoC 采集/编码侧，不切换 `/proc/lt6911_info/{power,hdmi_power,loopout_power}`，保留桥片 EDID/HPD 和持续环出。不能用移除 `clk_ignore_unused` 代替驱动的资源管理。

LT6911UXC 在驱动 probe 时上电，不以网页会话为供电边界。SoC 取帧则由视频
消费者触发：网页视频、协议/插件串流和小屏实时预览都计入需求，最后一个消费者
退出后解绑并 STREAMOFF；只有小屏时仍采集但不读编码包。独立 JPEG 截图在没有
现有采集时临时 STREAMON，完成后 STREAMOFF。登录网页或读取状态本身不启动取帧。

一分二向主机提供所选采集端 EDID 和环出显示器的公共模式。停止 SoC 取帧仍保留
采集端 EDID 约束，因此会话结束不会自动切为仅环出 4K60。若实现此模式，需另行
管理采集支路的硬件启停和 EDID/HPD 重新协商，验证后才能宣称支持自动切换。

## 无信号占位

无信号画面在后端编码，前端控制台不叠 Vue 占位图。画面来自 `/data/onekvm/cache/no-signal/current/<宽>x<高>.nv21`，由语言包或自定义图片生成。文件不存在时输出黑帧。`ax_no_signal.c` 把 NV21 转为 VC8000E 输入所需的 YUYV，尺寸不匹配时等比留黑边。`current` 指向变化后重新绘制，并以 IDR 开始下一帧。

首次绑定而 HDMI 未锁定时，后端分配默认 1920×1080 编码帧缓冲，把占位图写进其输入区，并以 5 fps 经正常 VC8000E 通道输出所选的 H.264 或 H.265。实时输入消失后，从首次检测到无信号起等待 3.2 秒，再停 VIN 并切换占位；即使 VIN 仍输出旧帧，也不能用这些帧重置无信号计时。Pro Desk 的常规模式切换在此窗口内恢复，避免向浏览器连续发送占位与新尺寸两个 IDR、引起额外解码停顿。真实断信号实测从关闭 HDMI 到占位 IDR 约 4.5 秒。已知无 HDMI 时不得反复重建 DMA 环。两种画面切换时都重新从 IDR 开始，使 WebRTC 及录制端可解码。

`/proc/lt6911_info/hdmi_rx_status` 只表示插头存在。判定锁定还要确认桥接芯片电源为 `on`、`status` 为 `new res` 或 `stable`，且宽、高、帧率均非零。占位期间每次编码前重新检查输入，信号恢复后启动 VIN 并切回实时帧。

`ax630c-once` 属于单独的 `onekvm-video-ax630c-diag` 包，可在独占编码器的条件下验证完整 H.264 输出。不要在 Core 正在采集时运行它。

## 输入模式切换

EDID 使用库级 ABI，不依赖采集会话。查询只读 `/proc/lt6911_info/edid_snapshot`。
写入接受带一个扩展块且两个校验和有效的 256 字节 EDID。后端先锁定所有
source 生命周期和 VIN 操作，拒绝仍被外部借用的原始帧，等待预览转换归还，
释放 TDP／VENC 的 VIN 导入并确认 STREAMOFF；失败时不访问 EDID 接口。
写入期间阻止重新开流，结束后由既有绑定／模式检测重建 VIN，并从 IDR 恢复。

UXC 永久设置写 `/proc/lt6911_info/edid`，使用既有 UXC Flash 协议，保留板型
字符串并回读校验；成功后清除旧临时覆盖，再重启桥片从 Flash 加载。相同 Flash
内容不重复擦写。临时设置使用内核 Shadow 接口；内核再次核对实际 UXC ID，保存
80EE、8010、B00A、B00B、B000，在 HPD 低期间先清 B00B bit 2，再双读原
Shadow，经 B00A／B0B0 写入、完整校验。恢复 MCU 访问后重新进入 RAM 访问
状态，再校验一次，最后恢复原控制位、索引和 HPD。Pro 在 B00B bit 2 置位时
可能从 B0B0 读到整块 `0x60`，因此原值读取和写后验证均须先清该位，不能只在
写入前切换。相同 EDID 仍执行 HPD 低／高并恢复控制状态，不写 RAM 数据。
只按位改变 HPD／Shadow 控制位。成功修改保持 8010=0，避免看门狗重载旧 EDID；
这与 MMF 已有 CSI 初始化策略一致，恢复非零看门狗后的新 RAM 保持性尚未验证。
读取和失败回退恢复原看门狗值。后端保留打开、写入或关闭阶段的原始 errno，
不能被关闭文件或恢复采集时的 errno 覆盖。回退失败时清除缓存并尝试保持 HPD 低，不能
把部分 EDID 宣告为成功。该事务不包含 Flash 控制器写入或桥片 GPIO 复位。

永久设置不保存或回放用户分区的 EDID 偏好。机型 hook 仅在首次初始化时设置
Flash 默认值，后续启动不覆盖用户永久值，也不在 Core 重启前恢复 RAM。
内核控制的桥片掉电恢复可重放本次启动的临时 RAM 值；整机重启后从 Flash
恢复永久值。缺少 Shadow 支持只禁用临时能力，不能禁用独立 Flash 写入。
C/D 仍走各自 Flash 协议及校验；C 不自动初始化。
驱动探测先读取 Flash 作为快照回退；完成上电等待后再校验 UXC Shadow，
成功后才创建临时接口。Shadow 不支持或读取失败时保留 Flash 快照，
不能因为临时能力不可用而让当前 EDID 查询变空。

LT6911UXC 的 HDMI 接收尺寸和 CSI 有效像素可能在不同时刻就绪。后端每 100 ms
检查桥片发布的模式；VIN 停帧时立即复查。确认新尺寸后重建 DMA 环并输出 IDR，
输出尺寸未变时保留编码器。只读 `rx_geometry` 是候选尺寸，必须连续确认并由
正式发布尺寸纠正；没有真实 VIN 帧时不能将候选视为已生效。

输入格式查询使用独立的原子缓存，不返回上一次 VIN 分配的尺寸。Core 的信号状态
轮询即使没有视频消费者也会读取驱动已发布的 HDMI 模式，并更新该缓存；绑定路径
使用相同的发布逻辑。因此关闭采集后切换 HDMI 分辨率，输入状态仍会更新，重新
开流时按当前模式建立采集和编码。格式查询本身不读寄存器、不等待 VIN 锁，也不
启动采集。短暂失锁时保留最后一个有效尺寸，是否有信号由独立状态表示。

停流及模式重建时，先等待预览／截图任务归还当前帧，再销毁两条 TDP 转换队列，
释放它们缓存的 VIN DMA-BUF 引用，随后解除编码器导入、停止并释放 VIN 缓冲。
转换完成并不等于导入缓存已释放；若把队列保留到新尺寸的第一帧才重建，旧采集池
会阻止新池分配。即使此前采集打开失败、VIN 文件已关闭，也必须清理这些引用。
编码缩放的 TDP 队列同样缓存 VIN 导入：每帧重新导出，最多 32 个导入引用整个
采集池。它在编码时不持 VIN 锁，由编码线程在同尺寸停帧恢复、模式重建及进入
占位前销毁。漏掉它时，Pro Desk 实测 2K 缩放输出同尺寸重建只分到 4 个采集缓冲；
按 96 MiB 采集池推算，4K 的六个缓冲占满整池，新池一个也分不到。

模式切换的无信号宽限为 3.2 秒，避免普通切换插入占位 IDR。真实断信号仍输出
占位图。H.264 VUI 声明 `max_num_reorder_frames=0`、`max_dec_frame_buffering=2`，
与编码器只输出显示顺序 I/P 帧的行为一致。

TC358743 可在稳定 `QUERY_DV_TIMINGS` 后重开采集；LT6911UXC 还需等待 CSI 像素。
提前停 VIN、重复武装 CSI 或提高寄存器轮询频率不能替代这一步。寄存器访问必须
受驱动锁保护，禁止用户态与内核驱动并发切换寄存器页。

桥片固件分析、差异镜像和读写工具由 `onekvm-firmware-lt6911uxc` 维护。固件优化
必须识别板型和原始版本，保留 EDID/校准数据，写前备份并完整回读校验；设备实验
和逐档测量不属于本流水线规范。

## SRTP 软件加密

AX630C 后端包不发布 `srtp-tx-offload` 或 Crypto ABI，设备服务默认选择软件
AES-CM；实现和边界见[软件加密策略](crypto-offload.md)。该策略只控制媒体加密，
VC8000E、TDP 与 VDEC 的硬件视频路径继续按本文执行。

C 的全 FF 空槽位表示沿用桥片固件默认值；可首次手动写入预设，但 API 不将
空槽位伪装成有效的当前 EDID，也不猜测固件内置 EDID 地址。

UXC Shadow 的寄存器依据为 2026-10-26 的 NanoKVM PCIe 实测，固件整片 SHA-256 为
`92a0098275ef49ddceec7b66dc648f00cc2e382a4bdb7188561ee3e50227247a`。
Pro Desk 已在 2026-10-26 验证 RAM 写入／回读、临时写入后整片 Flash
不变、永久写入在桥片重新绑定后保留且非 EDID 字节全部不变；恢复原值后
128 KiB Flash 与初始备份完全一致。登录网页的下拉框／独立应用按钮、
1080p120 HDMI 输入及真实画面恢复也已通过。测试仅改变显示器名称，未覆盖
源端 DDC 名称识别、新时序切换、整机重启后的临时值清除及桥片掉电时的
RAM 重放；C/D 不套用这些
Shadow 寄存器。证据见 `artifacts/pro-edid-deploy-20261026/`。

公共 ABI 提供 `edid_set_mode` 可选表尾时，Pro UXC 同时声明
`CAP_TEMPORARY`。临时模式只执行同一 VIN 暂停和内核 Shadow 事务，不创建、
暂存或更新偏好文件。Core 重启不改写 EDID；整机重启从 Flash 恢复永久值。
内核控制的桥片掉电／上电仍重放本次启动的当前 RAM 值。C/D 不声明
该能力，临时请求在停流或 Flash 访问之前拒绝。旧 ABI 头构建保留永久接口，
不声明无法描述的临时回调；公共 Core/UI 的新入口由对应任务交付。

HTTP 复用同一个 EDID 应用接口，通过请求体 `mode: "permanent"`／
`"temporary"` 选择；不增加独立的 Shadow API 路由。旧 `edid_set` 保持写 Flash。
