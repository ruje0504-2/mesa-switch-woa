# GPU 私有命令内存的写合并映射

每次提交时，CPU 会在 GPU 等待期间填充命令环、完成包、USERD、运行列表、命令副本和 QMD 镜像。
ARM64 上的写合并映射允许处理器合并相邻写入，可能缩短这一段的等待时间。尚未在 Switch 上验证性能和写入可见性，默认保持 `DXGK_MEMORY_CACHING_TYPE_NON_CACHED`。

## 启用范围

驱动每次进入 `StartDevice` 都会单独查询服务参数 `WriteCombinedMemory`。只有查询成功且读到四字节的 `REG_DWORD` 值 1 时，才尝试 `DXGK_MEMORY_CACHING_TYPE_WRITE_COMBINED`。缺值、类型或长度错误、其他数值和查询失败都会关闭写合并。其他调度设置的查询结果不会影响它。

启用后，命令内存、上下文实例、图形映像和驱动独占的叶页表会尝试写合并。系统拒绝时，同一笔分配再按 `NON_CACHED` 尝试一次。两次都失败时，调用方会收到失败状态。

NVDEC 的命令、码流、工作区和图像面也遵循同一选项。解码器通常在播放时才分配内存，启动时记录的 `WriteCombinedMemoryRoute` 无法反映后续分配是否回退。读回 NV12 时按行对处理，每次读完整的 64 字节分块。读取顺序与内存映射选项相互独立。

VidMm 可另行映射页表段和扫描输出段。为避免同一物理页出现缓存属性不同的 CPU 映射，这两个段固定沿用 `NON_CACHED`，包括所有分配重试。硬件启动使用的固件和工作内存也维持原属性。

写合并内存的写入可能延迟到达或改变顺序。发布运行列表、执行 TLB 作废和通过 BAR1 发布 GP_PUT 前需要数据同步屏障。围栏读回同样要等通道退出并完成同步。

## 诊断和对照

以下命令启用实验选项。将末尾的 `/d 1` 改为 `/d 0` 可关闭，删除该值也会恢复默认。设置在下一次设备启动时生效。

```cmd
reg add HKLM\SYSTEM\CurrentControlSet\Services\tegragpurender\Parameters /v WriteCombinedMemory /t REG_DWORD /d 1 /f
```

驱动在启动许可检查和资源分配前先将同一注册表键的路径值重置为 `0xffffffff`，两项耗时清零。
成功分配命令缓冲区后、硬件启动前执行测量，最后写入路径。该快照只覆盖测量时已完成的分配，后续创建的进程和上下文不计入。

| 注册表值 | 含义 |
| --- | --- |
| `WriteCombinedMemoryRoute` | `0xffffffff` 表示本次尚无有效样本，0 表示未启用，1 表示写合并分配成功，2 表示有分配回退到原属性 |
| `CommandMemoryClearNs` | 清零 144 KiB 命令内存的最短耗时，单位为纳秒，共四次 |
| `CommandMemoryLoadPageNs` | 以 64 位为单位读完一页 4 KiB 的最短耗时，单位为纳秒，共四次 |

对比时应核对本次设备启动结果和路径，再比较同一设备在 0 与 1 两种路径下的耗时。
这些计时只覆盖命令内存操作。应用帧率和硬件同步仍需单独验证。

## 本地验证

`tests/test_context_windows.c` 覆盖开关查询、跨启动复位、分配失败、回退、计时和私有映射。
`tests/test_paging_windows.c` 验证开关两种状态下页表段和扫描输出段的缓存属性及重试次数。
这些测试使用普通内存和模拟时钟，无法验证实机上的内存顺序或速度。

`tests/test_nvdec_memory_windows.c` 覆盖解码器默认分配、启用、回退和两次分配均失败的情况。`tests/test_nvdec_readback.c` 用独立地址公式逐字节核对图像，检查每个有效的 64 字节分块只访问一次。硬件实际执行的内存事务数需另行测量。
