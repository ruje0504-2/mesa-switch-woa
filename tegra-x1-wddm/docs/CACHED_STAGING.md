# 暂存表面用可缓存内存（可选，默认关闭）

窗口模式的位块传输里，系统向驱动要一张暂存表面，让 GPU 把程序的后台缓冲复制过去，再锁定它并由处理器读取，
见微软的 [D3DKMDT_STAGINGSURFACEDATA](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmdt/ns-d3dkmdt-_d3dkmdt_stagingsurfacedata)。
驱动的可映射内存默认是写合并的，适合处理器写入；处理器读取它时不经过缓存，很慢。

打开本选项后，这类表面改为申请可缓存的后备内存（`Cached` 标志）。GPU 不参与缓存一致性：GPU 写完之后、处理器读取之前，
处理器缓存里的旧内容必须清掉。微软文档说明，可缓存的分配用在不一致的段里时，由视频内存管理器在适当的时候处理，见
[DXGK_ALLOCATIONINFOFLAGS_WDDM2_0](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgk_allocationinfoflags_wddm2_0)。
这条路径是否每一帧都如此，要在实机上确认，所以默认关闭。

## 打开和确认

```
reg add HKLM\SYSTEM\CurrentControlSet\Services\tegragpurender\Parameters /v CachedStaging /t REG_DWORD /d 1 /f
```

驱动加载时读取该值，重启后生效。

- 画面：在窗口里运行每帧都有变化的程序，例如窗口模式的 D3D9 程序。若旧内容没有清掉，会看到上一帧留下的短横条，
  宽度是 16 像素（一条 64 字节的缓存行）的整数倍。看到就删除该值并重启。
- 开销：在同一画面下比较打开前后该程序和系统进程的处理器时间。没有变化说明没有用到这条路径，或读取不是瓶颈。

删除该值或改为 0，重启后恢复写合并内存。

## 如何核对窗口复制的目标

开启 KMD 的 ETW 提供程序 `c27c1f9b-62e8-4e21-b29b-6bb2d585c6d0`，级别 5，关键字 2。
事件 15 版本 1 在普通窗口 Blt 编码完成时记录一条。多次提交编码时只在最后一次记录，GDI 和 Flip 路径不记录。
仅在同一进程和线程、同一 Present 时间段内匹配唯一的窗口复制，并核对宽高、行距、格式。无法唯一配对时保留为未确认。

载荷按顺序为 10 个 32 位无符号整数，分别表示宽、高、源行距、目标行距、源格式、目标格式、
源分配标志、目标分配标志、子矩形数及编码的复制包总数。核对目标标志中的 `TG_GPU_ALLOCATION_CPU_CACHED` 位。
这能确认本次复制使用的目标分配申请了缓存。GPU 完成、CPU 读取的一致性和实际耗时仍需分别验证。

## 分配标志

`TG_GPU_ALLOCATION_CPU_CACHED`（`src/nouveau/vulkan/nvkmd/windows/allocation_abi.h`）让用户态驱动为处理器只读回的缓冲
和线性表面申请同样的内存。它只能与 `TG_GPU_ALLOCATION_CPU_VISIBLE` 同用，不能用于显示主表面。申请者在 GPU 写完之后、
读取之前，要自己用 `D3DKMTInvalidateCache` 作废对应范围。不认识该标志的旧内核驱动拒绝这样的分配，申请者因此要保留
不用它的路径。

## 验证范围

`tests/test_context_windows.c` 核对注册表值、哪些描述可以带这个标志、交给视频内存管理器的标志，以及打开和关闭时
暂存表面的创建和窗口位块传输。

尚未在 Switch 上运行。
