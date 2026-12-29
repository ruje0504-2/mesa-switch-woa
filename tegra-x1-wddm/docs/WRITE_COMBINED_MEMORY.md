# 处理器写给 GPU 的内存用写合并映射（默认打开，可以关闭）

每次提交时，内核驱动都要在 GPU 等待期间写命令内存：环、完成包、USERD、运行列表、命令副本和 QMD 镜像，
从十几 KB 到一百多 KB 不等。上下文的实例块和图形映像、驱动自己的叶页表、页表段也由处理器写入，再由 GPU 读取。

以前这些内存都按 `DXGK_MEMORY_CACHING_TYPE_NON_CACHED` 申请。在 ARM64 上这可能得到设备内存：每条存储、每条加载
各自成为一次总线访问，不能合并，也不能提前。公开 SDK 的 `um/overridecapabilities.h` 给较新的系统定义了能力
`OVRDCAP_ARM64_NO_DEVICE_MEMORY_ALLOCATION`，注释是“Allocated (PAGE_NOCACHE) memory is not device memory”，
可见在没有这项能力的系统上，不缓存的分配可能就是设备内存。

现在先申请 `DXGK_MEMORY_CACHING_TYPE_WRITE_COMBINED`。它同样不经过缓存，但处理器可以把相邻的写入合成一次传输，
读取时也可以一次取回一整条。系统拒绝时退回原来的类型。

写合并内存里的写入可能较晚到达，先后也不固定。GPU 要等寄存器写入（运行列表、TLB 作废、经 BAR1 发布的 GP_PUT）之后
才会去看这些内存，而每次寄存器写入之前都有一条 DSB，此前的写入都已完成。驱动在通道退出并执行 DSB 之后，
才从这块内存读回围栏。

视频解码器的内存（命令、码流、工作区和图像面）也这样申请。每解一帧，处理器都要把图像从图像面读出来重排成线性
NV12：1080p 是 3,342,336 字节。设备内存要为此做 208,896 次 16 字节的访问；写合并内存每次可以取回 64 字节，
所以重排时每条 64 字节只读一次，并且一次读完。

启动阶段用的固件和工作内存、扫描输出段不变。

## 关闭和比较

```
reg add HKLM\SYSTEM\CurrentControlSet\Services\tegragpurender\Parameters /v WriteCombinedMemory /t REG_DWORD /d 0 /f
```

驱动加载时读取该值，重启后生效。删除该值或改为 1，重启后恢复。

每次启动把结果写进同一个键：

| 值 | 含义 |
| --- | --- |
| `WriteCombinedMemoryRoute` | 0 表示已关闭，1 表示命令内存和页表段都是写合并映射，2 表示系统拒绝过，至少有一处用的是原来的类型。解码器在播放时才申请内存，不计入这里 |
| `CommandMemoryClearNs` | 清零 144 KiB 命令内存所用的纳秒数，取四次中最短的一次 |
| `CommandMemoryLoadPageNs` | 以 64 位为单位读完 4 KiB 所用的纳秒数，取四次中最短的一次 |

关闭和打开各启动一次，比较后两项，就能知道两种内存在本机上相差多少。计时事件（详细级别）里，工作线程记录的
标记 3 到 4 是写控制页，4 到 5 是复制命令，可以看到每次提交的变化。

## 验证范围

`tests/test_context_windows.c` 和 `tests/test_paging_windows.c` 核对注册表值、哪些分配使用写合并内存、系统拒绝或
关闭时的退回，以及两种内存都没有时的失败路径，`tests/test_nvdec_memory_windows.c` 对解码器的内存做同样的核对。
它们用普通内存代替，不能说明快慢，也看不到写入到达的先后。`tests/test_nvdec_readback.c` 把读出的每个字节与独立的
地址公式比较，并核对图像面的每条 64 字节只读一次。

尚未在 Switch 上运行。
