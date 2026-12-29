# 完成中断（可选，默认关闭）

内核驱动默认靠轮询得知一次提交已经结束：启动后立刻看一次围栏，250 µs 后再看一次，此后每毫秒一次。
高精度定时器可能比设定时刻晚到约 1 ms，见微软的
[High-Resolution Timers](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/high-resolution-timers)。
`HwQueuePacketCap` 默认为 1，下一次提交要等上一次的完成通知才会到来，这段时间 GPU 空闲。

打开本选项后，驱动自己的完成包在写完围栏之后再发一条 `NON_STALL_INTERRUPT`。GM20B 经 nonstall 线
（SPI 158，LIC 位 30）发出中断，中断例程确认 PFIFO 的通道事件并排队 DPC，DPC 唤醒工作线程去看围栏。

中断只决定何时去看。是否完成仍由围栏判断，轮询照旧进行，故障中断（SPI 157）不依赖它。
中断丢失、过早或多余时，最多改变查看的时刻。

## 打开和确认

```
reg add HKLM\SYSTEM\CurrentControlSet\Services\tegragpurender\Parameters /v CompletionInterrupt /t REG_DWORD /d 1 /f
```

驱动加载时读取该值，重启后生效。驱动启动时会将当时的状态写入同一键下的 `CompletionRoute`。

| 值 | 含义 |
| --- | --- |
| 0 | 没有要求打开，或启动没有走到这一步 |
| 1 | 已打开 |
| 2 | PFIFO 没有把通道事件送往 nonstall 树（`0x2528` 不是 `0x80000000`），只轮询 |
| 3 | 某个寄存器读回的值与写入不符，只轮询 |
| 4 | 采样前已因 PFIFO 失联或连续无效中断关闭，只轮询 |

运行中若 PFIFO 事件寄存器首次读取或应答后读回全 1，驱动立即在 LIC 屏蔽完成中断，保留故障中断，改用轮询。寄存器可读时，若连续 64 次中断均没有事件或无法确认，且相邻两次间隔均不超过 1 ms，驱动会关闭该线路并继续轮询。成功确认事件或间隔大于 1 ms 时重新计数。运行时的变化不会更新启动记录。

计时事件（详细级别）里，循环记录的标志 1 表示有提交在执行，标志 16 表示这次等待由完成中断结束。
线路工作正常时，提交期间的等待应当大多以标志 16 结束。

删除该值或改为 0，重启后回到只轮询。

## 验证范围

`tests/test_context_windows.c` 用内存里的寄存器核对各个闸门的开关、确认、关闭和与故障中断的先后，
`tests/test_worker_windows.c` 和 `tests/test_worker_platform_stall.py` 核对工作线程，后者按虚拟时间给出
从提交结束到驱动看到围栏的间隔。它的提交时长、中断延迟和定时器误差都是输入，不是设备上的测量。

尚未在 Switch 上运行。中断是否如期到来、省下多少 GPU 空闲时间，都要在实机上确认。
