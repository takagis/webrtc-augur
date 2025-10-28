**Converge复现**

**一、视频感知调度器**

通过利用编码器提供的实时视频信息进行数据包调度

该调度器能够识别每个**数据包所属的视频帧**、该**数据包的重要性及其依赖关系**，进而将数据包**分配**到**能优化接收端体验质量**（QoE）**的路径**上。

具体：

**拥塞控制**

**接收端**针对**已使用路径发送 RTCP**（实时传输控制协议）**反馈**

拥塞控制算法（谷歌GCC算法）会更新其**发送 / 编码速率**。路径 i
的发送速率$S_{i}$会根据该反馈计算得出。总速率为$\sum_{i = 1}^{n}{}S_{i}$。

编码器取该**总速率**与**会议应用程序设定的最大速率**中的**较小值**，将摄像头设备输入的帧生成
N 个 RTP（Real-time Transport Protocol，实时传输协议）数据包。

RTP 数据包发送至调度器。

n 代表所有可用路径中的活跃路径数量 ------
因为部分路径可能会根据反馈被禁用。此外，会**根据每条路径**的$S_{i}$**确定允许**的**最大数据包数量**，记为$P_{\max}$。该值将作为调度器调整数据包数量的上限阈值。

**优先级数据包**

**I帧、PPS 数据包及 SPS 数据包优先发快速通道**

+----------------+----------------------------+
| Priority level | Packets type               |
+----------------+----------------------------+
| 1 (highest)    | Retransmitted Packets.     |
|                |                            |
|                | （sent in response to NACK |
|                |                            |
|                | request）                  |
+----------------+----------------------------+
| 2              | Keyframes RTP packets      |
+----------------+----------------------------+
| 3              | SPS RTP packets            |
+----------------+----------------------------+
| 4              | PPS RTP packets            |
+----------------+----------------------------+
| 5              | FEC packets                |
+----------------+----------------------------+

完成时间$\text{cp}t_{i}\left( N \right) = \left( N \times k/rate_{i} \right) + rtt_{i}/2$，该公式表示在第i条链路中，以实测有效吞吐量（已计入丢包情况）和往返时间（RTT）传输N个数据包所需的时间，根据完成时间确定快路径。

Algorithm 1 Selecting Fast Path

1: Input: RTCP feedback of each Path𝑖.

2: rtt𝑖: RTT of the path i.

3: rate𝑖: Encoding rate of the path i in bytes/sec.

4: N: Total number of generated RTP packets.

5: k: The maximum RTP packet size in bytes.

6: Variables: 𝑐𝑝𝑡𝑖: Completion time of path i.

7: Output: 𝑃𝑎𝑡ℎ\_𝑖𝑑: Path ID of the fast path.

for each 𝑃𝑎𝑡ℎ𝑖 do

9: 𝑐𝑝𝑡𝑖= (𝑁∗𝑘/𝑟𝑎𝑡𝑒𝑖) + (𝑟𝑡𝑡𝑖/2)

10: end for

11: 𝑝𝑎𝑡ℎ\_𝑖𝑑= argmin (𝑐𝑝𝑡𝑖)

i 12: return 𝑝𝑎𝑡ℎ\_𝑖𝑑

若高优先级**数据包**的数量**超过**快路径上**允许**的**最大数据包数量**$P_{\max}$，则**剩余数据包**会根据自身**优先级**等级**分配到其他路径中传输**。例外：若前向纠错**（FEC）数据包无法**在其他路径中**容纳**，则会在其**生成时**对应的**路径上发送**。

若原路径也已满，继续原路径发送

媒体数据包：**无任何优先级**的媒体数据包，在剩余**可用路径间分配**，分配**比例**取决于每条链路已确定的**发送速率**$S_{i}$**占总可用速率的比值**

![](media/image1.png){width="1.8854166666666667in"
height="0.7604166666666666in"}

路径 i
的数据包分配量$P_{i}$会进一步调整，以考量多路径传输对视频体验质量（QoE）的影响。

**二、视频体验质量反馈机制**

获取**接收端**的**缓冲状态**与**视频帧构建过程信息**，向发送端**提供关键**的视频体验质量（QoE）**反馈，调整发送端对不同路径的发送状态**。

**视频体验质量（QoE）参数**

帧构建延迟（Frame Construction Delay，简称 FCD）和帧间延迟（InterFrame
Delay，简称 IFD）------ 来表征视频体验质量（QoE）

**视频体验质量（QoE）反馈**

针对接收端、慢路径：

接收端**通过 RTCP**
源描述（SDES）消息实时**记录当前帧率,**$\text{IF}D_{\exp}$=(1/**当前帧率)**。

对每一帧统计帧构建延迟（FCD）和 当前帧的早到 /
迟到数据包(根据快路径发送的当前帧最后一个到达数据包的时间判定)的数量α

当新帧进入帧缓冲区时，计算帧间延迟（IFD），若IFD\>$\text{IF}D_{\exp}$，反馈当前帧的α、帧构建延迟（FCD），以及指示造成影响的路径的路径
ID（path id）到发送端。

发送端根据α和路径
ID调整路径的数据包分配量$P_{i}$$P\_\{ i\} = \ \backslash begin\{ cases\} P\_\{ i\},\ \&\ \backslash alpha = = 0,\ \backslash text\{ 无反馈\}\ \backslash\backslash\ \backslash min\ \backslash left(P\_\{\backslash text\{ max\}\ \},\ P\_\{ i\} + \backslash alpha\backslash right),\ \&\ \backslash alpha > 0,\ \backslash text\{ 正反馈\}\ \backslash\backslash\ \backslash max\ \backslash left(0,\ P\_\{ i\} + \backslash alpha\backslash right),\ \&\ \backslash alpha < 0,\ \backslash text\{ 负反馈\}\ \backslash end\{ cases\}
$

若$P_{i}$变为零，该路径将被禁用。

若路径被禁用，将快路径中的某一个数据包复制一份，作为探测数据包，满足条件则恢复路径：$\left\lbrack \text{rt}t_{\text{fast}} - rtt_{i} \right\rbrack/2 < = FCD$

**三、视频感知与路径特异性数据包保护机制**

通过公式$\left( l_{i} \times P_{i} \times \beta \right)$计算路径i的前向纠错（FEC）数据包数量$\text{FE}C_{i}$，其中参数$\beta$会利用否定确认（NACK）进行动态调整。

若发送端收到 NACK
请求，则需通过公式$\beta = \left\lbrack 1 + \left( \text{NAC}K_{i}/\left( P_{i} - FEC_{i} \right) \right) \right\rbrack$来增加
FEC 数据包的数量（其中$\text{NAC}K_{i}$为路径i收到的 NACK
请求数，$P_{i}$为路径i的目标数据包总数）。

$\beta$默认值应该是1

**四、其它**

**RTP头部扩展**

![](media/image2.png){width="5.75in" height="1.4375in"}

通过添加路径ID、流级序列号和流级传输序列号等字段，对RTP进行了扩展，以支持多路径。

做了哪些改动？

启用 RTP 扩展功能（设X=1）；

新增Profile-specific扩展头；

扩展头里加了 3 个多路径相关字段：PathID（路径标识）、MpSequence
Number（多路径序列号）、MpTransport Sequence
Number（多路径传输序列号）。

怎么做的？

先把 RTP 固定头的X位（扩展位）设为 1，开启扩展能力；

按 RFC 5285 扩展规范，新增专用扩展头（含扩展 ID 和长度），预留字段空间；

在扩展头里填入 3 个自定义字段，按 "标识 + 数据"
格式组织，确保发送端和接收端能统一解析。

用处是什么？

适配多路径传输：PathID区分数据包所属路径，MpSequence
Number解决多路径数据包乱序问题，MpTransport Sequence
Number辅助拥塞控制和重传判断；

让 RTP 从 "单路径传输" 支持升级为
"多路径传输"，提升视频传输的稳定性（比如某条路径拥堵时，能通过字段定位并调整）。

**RTCP头部扩展**

![](media/image3.png){width="5.75in" height="1.1979166666666667in"}

为了支持多路径，在RTCP头部添加了两个字段：一个用于标识路径，另一个用于指示RTCP报告中每条路径特有的序列号。

做了哪些改动？

在标准 RTCP 接收端反馈包基础上，新增 2 个核心扩展，并调整 1 个字段标注：

新增PathID字段（绑定具体传输路径）；

新增Extended Highest Mp-Sequence Number
Received字段（多路径序列号的接收统计）；

调整Length字段标注为Length+8（适配新增字段后的包长度计算）。

怎么做的？

基于标准 RTCP 固定头（Version、P、RC
等）框架，在固定头后直接插入PathID字段，绑定反馈与路径；

将原 "单路径序列号统计" 扩展为 "多路径序列号统计"，新增Extended Highest
Mp-Sequence Number Received字段；

标注Length+8，明确包长度需包含新增字段，确保发送端 /
接收端能正确解析包结构。

用处是什么？

PathID让反馈能精准对应某条路径（如快 /
慢路径），避免发送端混淆路径状态；

Extended Highest Mp-Sequence Number
Received帮发送端统计多路径下的数据包接收情况（如是否丢包、乱序）；

适配多路径传输场景，让发送端能基于单条路径的反馈，针对性调整数据包分配（如减少丢包路径的数据包）。

**其它细节**

路径禁用期间，GCC
算法仍可通过反馈计算$S_{i}$,路径恢复后，基于GCC算法维护的$S_{i}$立即确定$P_{i}$的上限。
