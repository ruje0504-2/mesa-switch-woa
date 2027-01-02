# tgd3d：原生 D3D DDI → Vulkan 桌面候选

开发和推送目的地是 `tgd3d-vulkan`（原 `claude-vulkan`，现为仓库默认分支）。本分支的 Windows 构建默认开启
`tgd3d`，DLL 为 `TegraGpuD3DVk.dll`；Zink 的 `TegraGpuD3D.dll` 和注册入口
保持独立。构建开启不等于 Windows 已切换到这个 UMD。

**WDDM2.0 UMD／DXGI1.4 MPO1仍未通过原生验收。** `57a0845c`修正ROW_MAJOR缓冲区和
资源创建DDI错误后，真实DWM成功创建现代设备及15个buffer，但随后失败，未完成Present或切方向。
现代接口再次撤下默认声明，实现保留；KMD仍为WDDM2.6，不能将两个版本号混为一谈。
07:25 UTC已核对恢复5b66bbec UMD、Code0和原ICD／KMD，清理候选工具。详见
[资源入口结果](../../../tegra-x1-wddm/docs/UMD_LINEAR_RESOURCE_ADMISSION_20261116.md)。
双向GPU Fence、登录约5秒后启用及平台设置保持。恢复实屏尚未另行验收。
MakeResident预算裁减修正已包含在失败的57a候选中；不能据此认定预算为黑屏根因。
新补丁拒绝私有渲染／分页Fence的UINT64_MAX，防止错误放行和提前退休；ARM64/x64构建及本地
CPU控制通过，尚未安装。详见[匹配内核／Noble／WDDM核对](../../../tegra-x1-wddm/docs/WDDM26_CONTEXT_FENCE_AUDIT_20261116.md)。
显示资源写引用已接入NVK实际提交，包含16项分批、异步列表寿命和失败引用保留；ARM64/x64
CPU控制通过。但ShareObjects的NT共享前提及runtime kernel-resource输出仍未闭合，现代接口继续
关闭，新配套UMD/ICD未部署。[适用范围与控制结果](../../../tegra-x1-wddm/docs/DISPLAYABLE_RESOURCE_CONTRACT_20261116.md)。
这不是新Feature Level或完整D3D10一致性认证，MSAA、buffer RTV、UAV／视频仍有缺口。
Tegra DC列扫描和vkcube仍待验收，设备与产物的最新状态以
[交接记录](../../../tegra-x1-wddm/docs/TGD3D_COLD_BOOT_HANDOFF_20261113.md)为准。

实现路径是 **D3D runtime → WDDM UMD DDI → Vulkan → NVK → GM20B**，不链接 Gallium、
Zink 或软件光栅器。它不是应用侧 DXVK，也不是完整 D3D10/Vulkan 一致性认证。

## 早期诊断记录（2026-11-13，非当前设备状态）

已确认 DWM 使用本后端。此前测试组合为冻结 `.158`、`fcc53bf1` CPU同步UMD和
`7c677212` ICD，当时登录后自动启用。该组合通过了一轮五分钟实屏交互，用户随后多次
尝试天气与浏览器也正常；但之后文件夹卡住、Explorer自动重启，再次开文件夹仍
卡住，因此整体稳定性仍未通过。仓库默认仍开启GPU桥接；当前实机关闭桥接，不能
记为双向Fence已修复。已知像素、硬件旋转与vkcube尚未验收。
后续ICD补丁`d3423d26`修复meta操作漏恢复pipeline绑定标记，旧／新ARM64 CPU
控制分别退出1／0；第一次热切换失败后，从门控状态启动成功，用户确认“主文件目录正常”，
随后打开天气仍发生重启。bit14 KMD补丁`253bc813`已单独构建、签名并安装，
与修复ICD及`fcc53bf1` UMD组成用户指定的新测试基线；这一组合尚未通过稳定性验收。
原一次许可加启动任务的方案在用户重启后仍为Code43，已替换为KMD补丁`b916f531`
的持久`AllowNativeBoot`授权。17:26 UTC已真正安装`oem94.inf`，SYS哈希`c629328e…`；
无需登录或启动任务切换显卡。17:27重启后，用户报告在登录用户名出现前自动重启；
该次启动失败，尚无Code0或DWM加载证明。SD离线恢复的SYSTEM副本显示初始化各阶段
状态均为0，只说明对应初始化已完成，不能替代桌面验收。原生启动授权按用户要求保留。
这属于后续测试基线，不是稳定版本；当前实机UMD仍关闭双向桥接。
本轮修复标准主表面／影子表面的OpenResource：接受冻结KMD的48字节allocation描述，
不再强求不存在的72字节TGSR资源数据，沿用消费者句柄和现有backing。
同一CPU断言旧实现失败、新实现通过，ARM64/x64构建通过；实机重启问题是否改善待测。
后续顺序为修复启动与稳定性、着色器缓存和实测约60Hz垂直同步、已知像素、硬件旋转。
静止桌面按需提交，不以持续空转制造“60帧”。
详见[实机记录](../../../tegra-x1-wddm/docs/TGD3D_NATIVE_20261113.md)。

## 早期修正

最新诊断改动补齐设备创建的五个阶段、DXBC/SPIR-V前端与NVK/NAK后端、三段
跨队列提交以及CPU Fence等待的进入记录。进入状态为`E_PENDING`，不能当作
返回失败或成功；旧的成功CreateDevice/Present判定保持独立。等待结束保留原始
VkResult，销毁明确标记为DESTROY，避免此前统一标记READBACK的误判。
ARM64构建、12项CPU控制和14条实时/离线ETW传输通过；超时/设备丢失控制确认
未完成对象仍保留且没有CPU伪造完成。该诊断UMD已完成第三轮静止桌面观察，
窗口工具和日志问题使开窗未验收；这些结果不表示开窗重启已修复。

- 修复 Windows 头文件顺序、DDI `ClearRenderTargetView` 签名和错误的资源标志名。
- 接通 NVK 对私有 instance 请求的读取；只针对 Windows GM20B，普通 NVK/Zink
  instance 保持原来的选择规则。不设置 DWM 进程环境变量，也不改变 NVK 的公开能力。
- 将 42 个 D3D 常量缓冲绑定改为普通描述符集快照，消除原实现与 NVK 32 个
  push descriptor 上限的冲突。每次更新重建完整有效绑定，旧快照跟随提交退休。
- 每次提交执行 runtime signal → Vulkan wait/render/signal → runtime wait。
  Vulkan 提交还等待上次完成值，提供跨提交内存依赖。传输、独立渲染段和读回
  显式设置 barrier；失败的提交不推进已提交值、不排入完成等待、不用 CPU 伪造完成。
- `DONOTWAIT` Map 和 QueryGetData 可提交待处理命令，但不进入帧数回压等待。
  正常 Flush/Present 保留最多两个未完成提交的回压。查询跨越 128 个渲染段时继续
  分配查询池，不再静默丢弃后续统计；事件/时间戳包含之前延迟记录的 clear。
- 共享资源沿用 TGSR v1 的 72 字节元数据、runtime 自己的 allocation handle、
  paging fence 和 owner 回调。创建后对 NVK 返回的实际 rowPitch/offset 也做核对，
  ICD 必须明确确认导入了 runtime backing。GPU 映射、CPU 锁、runtime allocation
  按顺序释放；生产者销毁不借用或销毁消费者句柄。
- 交换链 identity rotation 后，跨逻辑资源缓存的 image view 以及已经延迟销毁的
  view 均在其 backing image/memory 之前退休。部分初始上传失败和设备丢失路径
  也先等在途工作退出，再返回 runtime backing。
- Present 保留 opaque DXGI token、runtime context 和返回状态，interval 0 请求
  覆盖为 interval 1；设备丢失状态锁存。QPC 回压时长按频率换算为纳秒。
  **interval 请求与 CPU 控制不证明实际 60 Hz**，仍需 KMD VBlank 和物理画面证据。

动态 512 MiB GPU 预算、GPU PMIC 桥、睡眠策略均未更改。CPU、风扇、SD 不在本轮
实现或发布范围内。Direct Flip、DX12 和具体游戏适配不在此次交付范围。

## 构建

`--red-primary-control`是独立的短时红屏诊断构建，默认不启用。它将旋转Blt替换为
720×1280 BGRA目标的纯红clear，并在SetDisplayMode交出同一个runtime allocation
前执行clear、提交及真实Fence等待；不创建旋转shader或采样源图。继续使用GPU
bridge，不能与`--cpu-sync-control`合用。测试后使用原有恢复流程还原正常UMD。
ETW事件19的phase0只表示clear录制；phase1表示其等待结果，后续SetDisplayMode、
Present及DC锁存要分别核对。红屏成功只证明本轮简化路径可用；黑屏时若尚未清屏
完成或交出地址，不能直接认定KMD失败。它不构成旋转、60Hz或稳定性验收。

需要 Meson/Ninja、LLVM-MinGW、Windows SDK/WDK 10.0.26100.0。
`build_tgd3d.py` 将所需 WDK 头复制到独立输出目录，生成五个文件：

- `TegraGpuD3DVk.dll`
- `tgd3d-contracts.exe`：生产代码加 Vulkan/runtime 替身，仅 CPU 控制
- `tgd3d-runtime-check.exe`：实际 Windows D3D11 runtime / FL10_0 / LUID 检查
- `tgd3d-trace-export.exe`：tgd3d ETW JSONL 导出；live 使用原始 QPC，离线兼容 v1/v2
- `tgd3d-trace-control.exe`：仅生成合成 ETW，验证记录传输，不创建 D3D/Vulkan 设备

```sh
python tegra-x1-wddm/tools/build_tgd3d.py \
  --out /absolute/path/tgd3d-arm64 \
  --cross-file /absolute/path/windows-arm64.ini \
  --sdk-include /absolute/path/sdk/Include/10.0.26100.0 \
  --wdk-include /absolute/path/wdk/Include/10.0.26100.0
```

该入口明确使用 `-Dtgd3d=enabled`，关闭 Gallium、OpenGL 和 Vulkan 驱动构建。
Meson 选项是 feature 类型：`enabled` / `disabled` / `auto`。旧 boolean 配置目录
需要重新配置到新目录。非 Windows 的 `auto` 不构建本后端。

子项目 `dxbc-spirv` 自己的默认配置关闭 C++ 异常，tgd3d 则以 `cpp_eh=default` 构建它：内存不足时它在
转译中途抛出 `std::bad_alloc`，由 tgd3d 捕获。32 位代码没有展开表时，异常到不了 tgd3d，应用会被直接终止。
Meson 只在首次配置时采用 tgd3d 给出的值，已有的构建目录须再传入 `-Ddxbc-spirv:cpp_eh=default`；
`build_tgd3d.py` 总是传入。
Zink UMD 和独立 ICD 构建入口明确禁用 tgd3d，各自只构建对应组件。

必须配套包含本轮 `nvk_embedded_instance_info` 消费端的 NVK ICD，放在 UMD 同目录。
只换 tgd3d DLL，不能让旧 ICD 自动理解这个私有请求。ICD 继续使用现有
`src/nouveau/vulkan/nvkmd/windows/build_icd.py`、相同 SDK/WDK 与 ARM64 工具链，
单独输出。源码、部署、实机验证和恢复由执行当前目标的窗口统一负责；KMD 先冻结于已追溯的 `.158`，只有故障证据支持时才单独修改。
具体已构建文件、提交和 SHA256 记录在交付清单，不用包号替代 UMD/ICD 身份。

## 着色器二进制缓存

tgd3d使用Shader Object，因此单纯启用NVK的pipeline cache不会覆盖此入口。
现在通过`vkGetShaderBinaryDataEXT`保存编译后的二进制，命中后以BINARY类型在当前
VkDevice重新创建Shader。DXBC反射和SPIR-V生成仍执行，缓存主要省去重复NVK/NAK编译；
不缓存或跨设备复用VkShader句柄。

复用本支线`16a0c400`已有的Win32 blob cache（该后端源码本轮不变）：后台低优先级写入、
原子发布、内容校验、跨进程协调和淘汰。tgd3d独立缓存目录的磁盘上限为128MiB，
与512MiB GPU预算无关。默认启用，沿用`MESA_SHADER_CACHE_DIR`和
`MESA_SHADER_CACHE_DISABLE`；目录不可用或缓存损坏时正常编译。
key包含SPIR-V、stage/nextStage、创建flags、描述符布局版本/槽位及shaderBinaryUUID/Version。
只有INCOMPATIBLE_SHADER_BINARY会删除旧条目并重新编译；创建中的OOM/设备丢失保持原错误。
导出缓存本身的OOM不使已创建Shader失败，若导出发现设备丢失则销毁尚未提交的新对象并报错。

参考Vulkan 1.4头文件revision354及2026-11-13核查的
[Shader Object二进制获取](https://docs.vulkan.org/refpages/latest/refpages/source/vkGetShaderBinaryDataEXT.html)、
[创建约束](https://docs.vulkan.org/refpages/latest/refpages/source/VkShaderCreateInfoEXT.html)和
[UUID/版本兼容约定](https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceShaderObjectPropertiesEXT.html)。
二进制输入/输出均按16字节对齐。ETW事件18的arg0为0未命中、1加载成功、2排入缓存写入；
arg1为二进制字节数。写入事件不代表落盘，实机须另测新进程/重启命中和实际编译耗时。
当前仅完成CPU控制与交叉构建，尚无Switch上的缓存收益和画面正确性验收。

### 由驱动线程生成代码

磁盘缓存没有命中时，创建着色器的时间主要用在`vkCreateShadersEXT`内的编译。转换仍在创建时完成，反射和
转换错误照旧由创建报告；代码改由驱动自己的线程生成，创建随即返回，应用可以接着创建下一个着色器：

- 队列中有工作时才建立线程，最多3个，并给创建着色器的线程留出一个处理器；空闲2秒后自行退出。缓存命中的
  着色器不进入队列。等待的着色器超过64个、无法建立线程时，由创建者自己编译。
- 绘制或分派需要的程序还在队列中时，由它取出并自己编译；已有线程在编译时等待该线程。以后的绘制没有额外开销。
- 线程只使用Vulkan设备和磁盘缓存，不调用runtime回调，也不接触DDI对象。`ShaderJob`保存编译所需的全部内容，
  着色器因此可以先被销毁：还在排队的程序直接删除，正在编译的留到编译结束和最后使用它的提交完成之后。
- 销毁设备时丢弃排队的程序，等待正在进行的编译。线程持有设备结构和模块的引用，不需要等它们退出。进程退出会
  终止其他线程，此后不再等待它们，也不等待它们可能持有的锁。
- 提前编译失败时创建已经成功返回。首次使用时再编译一次；这次也失败才报告错误，与其他版本的编译失败相同。

D3D10/11用`D3D10DDI_CREATEDEVICE_FLAG_DISABLE_EXTRA_THREAD_CREATION`、D3D9用未置位的`AllowMultithreading`
禁止驱动建立线程，二者都遵守。微软文档另外建议窗口模式的D3D9程序不使用驱动的多处理器优化；创建设备时还不知道
窗口模式，这里没有遵循：总工作量不变，线程只在编译期间存在。

`TGD3D_SHADER_THREADS=0`关闭后台编译，`=1`和默认设置均只在应用允许时使用线程。
ETW事件`SHADER_PHASE`的阶段3是线程中的
编译，阶段4是绘制遇到尚未就绪的代码。主机测试见`tests/program_contracts.cpp`和`tests/host`的`with-threads`；
尚未在Windows和实机上验证。

## Direct3D 9 的调用队列

D3D9游戏大多是32位程序，驱动也随之在模拟下运行，一次绘制连同状态变化要占用应用线程约一千到数千条指令。
`TGD3D_D3D9_WORKER=1`时，runtime得到的设备是`QueuedDevice`：应用线程只把调用和参数写入环形队列，由驱动
自己的线程按相同顺序执行。**默认关闭**，尚未在Windows和实机上验证。

- 队列可接收状态、缓冲绑定、着色器常量、绘制（从用户内存绘制时连同顶点和索引，不超过64 KiB），清除、
  填充和GPU表面之间的拷贝，发出查询，以及下述动态缓冲的锁。其余调用要返回内容，或者会使用返回后可能改变的
  内存：先清空队列，再由应用线程直接调用驱动。因此驱动看到的顺序与没有队列时相同。
- 任何时候只有一个线程在驱动内，即拿着"轮次"的那个。应用线程需要驱动时收回轮次，最多等待工作线程正在执行
  的那一次调用，剩下的调用自己完成；它不等待尚未醒来的线程，没有工作线程也能继续。
- 工作线程调用runtime回调之前，应用线程以`pfnSetAsyncCallbacksCb(TRUE)`声明；收回轮次之后、自己调用驱动之前
  以`FALSE`撤销。runtime没有提供这个回调、只有一个处理器或声明失败时不使用队列。
- runtime可能在一次调用返回之前、在同一线程上再次进入驱动，例如在`pfnPresentCb`或`pfnSetAsyncCallbacksCb`内。
  这样的调用不写入队列，立即直达驱动；从声明或撤销中进入时，先执行此前写入的全部调用。应用线程原本正要写入的
  那次调用排在它之后，并重新判断能否排队。
- 这样的调用也可能销毁另一次调用正在使用的对象，所以它返回之后一律按句柄重新查找，已绑定的内容以驱动为准。
  销毁、加锁或改变缓冲、索引、顶点声明的绑定若发生在仍有调用排队的时候，此后不再排队；已经写入的调用照常执行。
- 一次调用只凭句柄认得对象，句柄就是对象的地址。从另一次调用内部销毁的表面、查询、顶点声明和着色器，其内存
  保留到最外层的调用结束且没有调用排队为止，其间同一地址不会出现另一个对象。所以外层的调用和排队的调用要么找到
  原来的对象，要么找不到而被驱动拒绝。排队的绑定被拒绝时，只有对象确实已经销毁才改为什么也不绑定，因其他原因
  被拒绝则与没有队列时一样保留原来的绑定；为已不存在的缓冲准备的`DISCARD`内存就地释放；绘制此时若会读取写入
  队列时没有一并带走的应用内存，则不执行，与其他排队调用的失败一样报告。
- 从排队的调用内部直接进入的绘制，看到的是驱动当时的绑定。其中若有应用内存，应用可能已在后面排队的调用中换掉
  绑定并释放了它，所以不读取，当时就返回`D3DERR_INVALIDCALL`。缓冲此时都还在，包括位于应用内存中的，照常绘制。
- 按微软关于`pfnSetAsyncCallbacksCb`的文档，声明之后runtime在回调中只记下设备丢失，到撤销时才处理，因此创建、
  销毁和加锁应当只在应用线程上这样进入。实现不依赖这一点：若来自工作线程，它先等应用线程离开队列的函数，或者
  确认后者正在等待轮次，再改动双方都会查看的内容。
- 带`Dynamic`标志的缓冲可以在读取它的调用仍在排队时被锁定。`NOOVERWRITE`直接得到当前内存：应用承诺不改动
  那些调用读取的部分，驱动执行绘制时也只读取该次绘制需要的字节。`DISCARD`得到另一块内存，队列执行到这次锁定
  时才换入，换下的内存以后再用；每个设备最多额外占用32 MiB。其他方式的锁、嵌套的锁先清空队列。读取已锁定缓冲
  的绘制不排队。
- 驱动执行绘制时不看所需范围之外的内容，所以零散绘制的大型动态缓冲会在帧末（`Present`，此时没有调用在排队）
  分批补传，锁定中的缓冲除外。
- 绑定渲染目标或深度模板时先清空队列，立即报告绑定失败，避免后续绘制或清除误写到旧目标。
- 排队的绘制、清除、填充或拷贝失败时，由下一次绘制、清除、填充或拷贝返回第一个错误，该次调用照常执行。
  绑定缓冲、索引或顶点声明时的无效参数不排队，当时就返回错误。其他设置写入队列后都返回
  `S_OK`：驱动拒绝的取值与直接调用时一样不改变状态，也照常记入事件`LEGACY9_FAILURE`，但runtime得不到返回值。
- `GetQueryData`在发出查询的调用执行之前返回`S_FALSE`，不清空队列。
- 销毁设备、`Flush1`、`Present`、创建和销毁资源都先清空队列。进程退出会终止其他线程，此后不再等待它们。

微软文档建议驱动在窗口模式下不使用多处理器优化，以便各进程公平地分享系统资源。这里有意不区分窗口模式：单个
线程执行的是原本就要在应用线程上完成的工作。`TGD3D_D3D9_WORKER`为`0`或未设置时不使用，`1`总是使用，其他单个
字符表示遵守runtime创建设备时的`AllowMultithreading`。ETW事件31的操作14记录创建标志和是否启用，15、16记录移交、
唤醒和等待的次数以及由应用线程自己完成的部分。有计时会话时，事件30的种类8在每次`Present`之前分段记录收回轮次的
等待、告知runtime、由应用线程执行剩余调用的时间和剩余字节数，与`Present`自身的计时前后衔接、互不重叠。主机测试见
`tests/call_queue_contracts.cpp`、`tests/legacy9_call_queue.inc`和`tests/host`的`with-worker`。

## 动态缓冲的后备存储

资源的第一份存储不变：现代设备由runtime分配，共享、主表面和OpenResource的资源始终如此。
GPU仍在使用的私有缓冲被`WRITE_DISCARD`、整体更新等操作改名时，新存储改由UMD自己的池提供，
不再逐次创建VkBuffer和runtime allocation：

- 小于256 KiB的取slab槽位，每倍程四档（256 B起）；同档首个slab为64 KiB，再增加时逐个加倍到
  1 MiB。更大的取同一档位的空闲独立分配。两者各自最多保留32 MiB空闲内存；slab连续256次提交
  未用即逐个归还，`Trim`归还全部空闲部分。
- 槽位只在最后使用它的提交由队列Fence证明完成后重用。等待列表按提交序号分桶，表项随slab分配，
  归还过程不申请内存，内存不足或设备丢失时也成立。
- 池内存不足时先查找已完成的工作，再退回runtime分配，由其裁减其他资源后重试。
- 池内缓冲没有自己的runtime allocation：Offer后内容保留但禁止使用，Reclaim报告未丢弃；
  优先级和驻留查询按常驻内存回答，runtime也不能单独换出它。

`TGD3D_RESOURCE_SLICE_REUSE=0`使每次改名都重新向runtime分配，仅供对照。ETW事件40在设备销毁时
记录新建slab数、改名次数和slab内存峰值（arg0为1/2/3）。

### 视频解码

每个解码器复用一块与内核驱动交换帧的内存（`decode_packet()`）。驱动直接在其中拼接码流，
从同一位置读取返回的图像并写入纹理。请求未送达或响应头校验失败时，驱动不会把请求内容当作图像读取。

### 视频纹理和输入缓冲

解码器的输入缓冲、NV12 输出纹理和用于读回的 NV12 staging 纹理均使用本进程的普通内存
（`process_slice_alloc()`）。CPU 通过缓存读写这些资源，GPU 不直接访问它们。这样可以避免
从写合并显存中读取码流和图像。例如，紧密排列的 1080p NV12 图像每帧占 3,110,400 字节。
实机性能收益尚未测量。

Offer 成功后资源保留原内容，Reclaim 前禁止读取解码输入、开始向输出纹理解码或清空该纹理。
Reclaim 报告内容未丢弃。Trim 不驱逐进程内存，最后一个使用者归还时立即释放。
NV12 纹理仅支持与 NV12 纹理互拷。解码器的专用输入缓冲支持 CPU 映射，不支持资源间拷贝。

## 与配套 NVK 的直接绑定

`createDevice`向同一版本的NVK查询私有绑定接口（`nvk_tgd3d_binding_query`）。NVK核对版本和结构
大小并返回同一个VkDevice后，图形阶段的绑定不再经过描述符集：

- 常量缓冲按GPU地址、大小和槽位设置，槽位内容保持到命令缓冲结束。绘制只传递已改变且当前
  着色器会读取的槽位；更换着色器不使其他槽位失效。
- 每个阶段的16个采样器和前32个SRV（D3D9为48个，覆盖16个采样器各三种纹理维度）以32位句柄
  写入根表。采样器倒序、SRV正序排列，常用槽位相邻，可合成一段写入。图像和缓冲SRV使用同一组
  句柄；空槽位和种类不符的SRV为0，空采样器使用默认采样器。
- 其余SRV（D3D11的32至127号）仍用普通描述符集快照。UAV、计算着色器和内部拷贝不变。

绑定方式属于着色器身份，写入程序内化与磁盘缓存的键。其他Vulkan驱动、不匹配的NVK，或设置
`TGD3D_DIRECT_BINDINGS=0`时，全部使用原有的描述符集快照。

## GM20B 原生绘制与着色器

所有进程默认请求这些优化，不看进程名；NVK 核对芯片、接口版本和结构大小后才授予。
TGD3D_GM20B_UAM、TGD3D_GM20B_DRAW、TGD3D_GM20B_STATE、TGD3D_GM20B_BATCH、
TGD3D_GM20B_COMMANDS、TGD3D_GM20B_COPIES、TGD3D_GM20B_MEMORY、TGD3D_GM20B_SUBMIT、
TGD3D_GM20B_CONTEXT、TGD3D_GM20B_PAGING 和 TGD3D_GM20B_BLITS 分别控制着色器编译、绘制命令、图形状态、
绘制合批、自有命令内存、自行记录的拷贝、自有显存、自行提交、渲染与呈现共用上下文、由 GPU 等待分页，以及
自行记录的缩放、mip 和局部清除，在进程创建设备前单独设为 0 即可关闭其中一项，用于对照。图形状态以绘制命令
为前提，合批、自有命令内存、自有显存和 BLITS 以图形状态为前提，拷贝和自行提交以自有命令内存为前提：前提
关闭时，依赖它的各项一并失效；共用上下文和由 GPU 等待分页不依赖其他各项。变量不存在、为空或为 1 时启用，
其他任何值都关闭。需要配套的 tgd3d、NVK 和 KMD，尤其要保持两侧 MME 版本一致。UAM 还需要在受保护的驱动目录内随 UMD 部署同版本的
[ARM64 编译器](gm20b/README.md)。缺少助手、助手迟到、设备不匹配和不支持的着色器均使用常规
编译路径。
单个着色器编译超过十秒，助手自行退出，此后的着色器都走常规路径。最后一个
设备销毁或进程结束时，系统随作业对象结束助手，不论它是否仍在编译，销毁
设备不等待它。
默认请求不代表每个着色器或每次绘制都命中，命中情况以下面的计数为准。

tgd3d 仅在同一设备的一次命令录制期间借用 NVK 的写入位置。渲染状态稳定且
空间足够时，Draw、DrawIndexed 及两种实例化调用直接写入一条完整的 Maxwell
绘制宏命令。初始状态、待刷新绑定、录制错误和缓冲边界交给原命令处理。
除 CONTEXT 让两个上下文合为一个、PAGING 把对分页的等待从 CPU 移到 GPU 外，本节各项都不改变
资源寿命、队列、提交同步及桌面呈现；
所有各项都不更改交换链、屏幕方向或扫描模式。

启用 STATE 时，渲染通道从开始到结束由 tgd3d 自己写成 Maxwell 命令：目标与清除、
光栅化、深度模板、混合、视口和裁剪、顶点输入、顶点/索引/常量缓冲、纹理句柄及
着色器。tgd3d 记住硬件现有的值，只写入差异，不经过 VkCommandBuffer 的图形状态。
NVK 仍提供着色器、图像及其视图的编码，记录计算、多重采样解析和统计类查询，并提交含有这些
内容的录制。下列通道仍由 NVK 记录：

- 着色器使用 UAV、流输出或没有句柄的 SRV（D3D11 的 32 至 127 号）；
- DrawIndirect 类调用和 DrawAuto；
- 多重采样目标、强制采样数，以及线性布局的目标。

启用 BATCH 时，由 tgd3d 自己录制的通道内，绘制有三种写法（上面仍由 NVK 记录的通道不受影响）：

- 起点小于 65536、顶点或索引数小于 4096 的单实例绘制只占一个字。连续的绘制之间没有
  其他命令时写进同一个数据包，最多 1024 次，合批即指此。基准顶点或起始实例改变时先写
  相应寄存器，再开始新的数据包；
- 超出上述范围的单实例绘制直接写起止命令、起点和数量，共五个字；
- 其余仍调用 NVK 的绘制宏：每次接手 3D 引擎后的第一次绘制、多个实例的绘制（不论实例
  多少都是一次调用），以及 SV_VertexID 或 SV_InstanceID 所需的起始值与上次宏调用
  不同的绘制。

状态、绑定、常量、查询、清除、换段和提交都会结束当前数据包，因此绘制顺序和每次绘制
看到的状态不变，也不需要为合批延迟或重排任何调用。这与另外两项功能不同：DRAW 仍为每次
绘制写一条宏调用，由 GPU 前端逐次展开；TGD3D_D3D9_WORKER 把 D3D9 调用交给另一个线程，
不减少命令。

启用 COMMANDS 时，上述通道以及它们之间的屏障、图像首次使用、录制开头的缓存失效和结尾的
等待都写入 tgd3d 自己的内存（`gm20b/commands.h`），录制时不需要 VkCommandBuffer：

- 每块容纳 64 KiB 命令，前面留有提交头的位置，写满后接下一块。KMD 在提交时复制命令，
  因此这些内存只供 CPU 访问，提交返回后即可重用；常驻 16 块（1 MiB），或上一次录制用到的数量。
- 录制中出现仍由 NVK 记录的内容时，已有的命令先按顺序接入它的命令缓冲，屏障随后由最后
  记录的一方写出。整次录制都没有这类内容时，NVK 的命令缓冲只作提交的容器，不含它自己的
  任何命令。
- Windows 上接入时不复制命令；提交线程不是调用线程时则复制，因为它可能晚于内存重用。
- 遮挡查询和时间戳也由 tgd3d 写成命令，在 NVK 记录的通道内同样如此。GPU 把每个结果写进
  tgd3d 自己的缓冲，每个 16 字节，提交的 fence 完成后才读取；写时间戳不再结束当前通道。
- 统计类查询仍由 NVK 记录，因为其中计算着色器的次数由它统计。这类查询处于活动状态时，
  每次录制都会重新开始计数，因此都要经过 NVK。
- 创建设备时申请不到第一块内存，就继续写入 NVK 的命令缓冲，查询也都使用 Vulkan。录制中途
  申请不到下一块时按设备丢失处理，已有的命令不会提交。

启用 COPIES 时，缓冲之间、缓冲与图像之间、图像之间的拷贝，以及缓冲填充，由 tgd3d 直接写成
GM20B 复制引擎的命令（`gm20b/copies.h`），也不需要 VkCommandBuffer。上传纹理和更新缓冲区都
属于此类：

- NVK 多用计算着色器做这些拷贝，之后要重新设置计算状态；复制引擎不占用 3D 引擎，也不改变
  它的状态。没有依赖关系的拷贝可以同时进行。后一次要用到前一次的结果时，由复制引擎按顺序
  执行，不必等待整个 GPU；
- 绘制、NVK 记录的命令和提交结尾之前，都先等复制引擎完成；
- 按元素拷贝而不看其含义，因此各种颜色、深度和压缩格式都可用。只取深度模板图像中的一个分量、
  两侧元素大小不同，以及 NVK 不愿给出布局的图像，仍由 NVK 拷贝。清除部分区域、生成 mip 和
  缩放不是拷贝，见下面的 BLITS；多重采样解析仍由 NVK 记录；
- 复制引擎与计算着色器在大块拷贝上的 GPU 耗时尚未在掌机上比较过，这里只确认减少了 CPU 工作
  和命令数。

启用 BLITS 时，驱动自己发起的绘制和局部清除也由 tgd3d 写成 Maxwell 命令（`tgd3d_blit.cpp` 的
`native_blit()`、`tgd3d_clear.cpp`），不再经过 NVK 的渲染通道或 vkCmdBlitImage：

- 包括 DXGI 的缩放和旋转、D3D9 在 XRGB 与 ARGB 之间的拷贝，以及 GenerateMips。每次是一个全屏
  三角形，读取源图像的哪一级、哪一层写在绘制的起始顶点和起始实例中；一次实例化绘制写完所有层；
- 之后只重写与应用状态不同的部分：硬件现有的值照常记录，不需要全部重新设置；
- 已绑定目标的局部清除在当前通道内完成，不再结束通道；其他目标的局部清除自成一个通道。矩形覆盖整个
  目标时与普通清除一样，可以推迟到下一个通道开始时进行。最多推迟 32 个，再多就先全部执行，所以推迟清除
  不需要分配内存；
- 源图像是多重采样、整数格式、无类型格式、深度或三维图像，或者目标没有 tgd3d 可用的布局（例如线性图像）
  时，仍由 NVK 记录。着色器、采样器或内存不可用时也是如此，此时还没有写入任何命令；
- GenerateMips 连所需的视图也无法创建时放弃设备：这个入口不允许报告内存不足，而应用会以为各级都已生成。

启用 MEMORY 时，缓冲和图像的显存也由 tgd3d 自己管理（`runtime_memory_create()`）：向 runtime
申请 allocation，请求常驻并映射 GPU 地址，不经过 vkAllocateMemory：

- 常驻和映射都排在同一个 paging queue 中，因此最多等待一次，两者都已完成就不等待。由谁等待、何时
  等待见下面的 PAGING。地址需要按 4 KiB 以上对齐时，先向系统预留一段再映射到其中，随 allocation
  一起归还；
- 图像的布局和页表种类仍由 NVK 计算，映射后把地址告诉它。缓冲平时没有 VkBuffer，只有 NVK 记录的
  命令要用到时才创建一个（`slice_buffer()`），指向同一地址；
- 从 D3D11.1 接口起，runtime 可以 Offer 的每个资源各有自己的 allocation。其余缓冲仍由前面所述的
  池按槽位或整块分配，池的内存改由这里提供；
- 内存不足时先归还空闲内存、换出空闲资源再试，仍不够则报告内存不足。系统以意料之外的方式拒绝
  时，此后的内存都改由 NVK 申请，已有的照常使用；
- 常驻状态属于 runtime 的设备，因此只用于通过 runtime 队列提交的设备。共享、主表面和 OpenResource
  的资源，以及 NVK 要为其另备一份模板数据的 D32_SFLOAT_S8_UINT 图像，仍走原来的路径。

启用 SUBMIT 时，没有 NVK 记录内容的录制由 tgd3d 直接交给 runtime 的提交回调
（`runtime_queue_submit()`），不再开始、结束或提交 VkCommandBuffer，也不经过 vkQueueSubmit2：

- 用的仍是 NVK 队列的那个 WDDM 上下文。两种提交在同一上下文中按先后执行，围栏、所写主表面的
  声明和设备丢失的处理都不变，因此可以任意交替。每块命令是一次提交，KMD 照常检查；
- 描述符表或着色器的局部内存变大、有数据要等待上传时，仍由 NVK 在提交前处理。它用一个计数器
  表明有没有这类事情，没有时不必调用它；
- 完成进度直接读取 runtime 围栏的映射值，CPU 等待也用 runtime 的回调，不经过 Vulkan 信号量。
  围栏值变为全 1 仍按设备移除处理，不当作完成；
- 需要 runtime 的上下文和围栏，设备使用 NVK 自己的 KMT 队列时不启用。

启用 CONTEXT 时，NVK 的队列直接使用 runtime 呈现和同步所用的那个 WDDM 上下文，不再另建一个
（`tgd3d_runtime_queue.cpp` 的 `create_context()`）：

- 渲染、呈现，以及 runtime 代应用排入的等待和信号（键控互斥体、共享围栏）都在同一上下文中，按排入
  的先后执行。原来两个上下文之间的一次信号和两次等待因此不再需要：提交之前等 runtime 的上下文
  走到这里，以及提交之后让它等渲染完成。每次提交只剩提交本身和供 CPU 查看进度的一个信号；
- 经 vkQueueSubmit2 提交的录制同样如此，与 SUBMIT 是否启用无关；
- 上下文此后归队列所有，由它在排空之后销毁一次。销毁失败时保留句柄，设备销毁的后续步骤再试；
- 设备使用 NVK 自己的 KMT 队列时不启用。

启用 PAGING 时，新图像的映射和常驻，以及换回曾被逐出的内存，不再让 CPU 停下来等 paging queue
（`gate_paging()`）。常驻和映射请求仍在原处发出，只是改由 GPU 等待其完成：

- 下一次提交或呈现之前，在 runtime 的上下文中排入一次对 paging 围栏的等待，值取此前所有请求中最大的
  一个。一次加载许多纹理时，原来每个纹理可能让 CPU 等一次，现在合起来最多让 GPU 等一次；围栏已经
  到达就不等。所有渲染都排在这次等待之后：与呈现共用上下文时本来就有先后，否则渲染上下文要等 runtime
  的上下文先走到这里。由 NVK 提交的录制也是如此；
- CPU 在自己要访问这块内存之前仍会等待，把它逐出、Offer，或在从未使用时就归还之前也一样。要由 CPU
  写入的缓冲和上传内存因此没有变化；
- GPU 的等待排不进去时改由 CPU 等待。围栏变为全 1 表示设备已移除，不当作分页完成：提出请求时、CPU 映射前
  和提交时都会核对，请求当时就已完成、没有值可等时也一样；
- 归还内存前的等待失败而设备仍在时，paging queue 可能还会去映射那段地址。此时不单独归还地址，预留的
  区间留到进程结束；只用 `Deallocate2` 归还 allocation，并且不声明它已无人使用，系统因此会等先前排入的
  命令完成后再销毁它；
- 共享、主表面和由 NVK 映射的内存仍由 CPU 等待。

两种通道可在同一次录制内交替，后接手的一方重新设置自己依赖的全部状态。因此
在同一组目标上混用时会多出通道切换及其屏障。所有应用的 D3D9、D3D10 和 D3D11
使用同一实现，结果目前只在主机上以命令流模型和 KMD 校验代码核对过，尚未在掌机
运行。

ETW 事件 30 的提交记录中，value[5] 高低各 32 位分别统计直接绘制和回退，
计数都为零也可能是未协商。事件 58 记录着色器导入。事件 59 的 arg0 是
提交序号，arg1 高低各 32 位分别统计绑定 UAM 顶点、像素程序的绘制次数。
事件 60 的 arg1 低 32 位是状态刷新后仍直接写入的绘制次数。事件 61 的 arg0 同为
提交序号，arg1 高低各 32 位分别是 tgd3d 自己记录的通道内的绘制次数和通道数，
总数见事件 30；STATE 未启用或未获授予时没有事件 61。事件 62 的 arg0 同为提交序号，
arg1 高低各 32 位分别是写成一个字的绘制次数和所用的数据包数，两者之比就是平均每批的
绘制次数；BATCH 未启用或没有这类通道时没有事件 62。事件 63 的 arg0 同为提交序号，
arg1 高低各 32 位分别是写入自有内存的字数和 NVK 中途接手的次数，次数为 0 表示这次提交
不含 NVK 记录的命令；COMMANDS 未启用或没有自有内存时没有事件 63。事件 64 的 arg0 同为
提交序号，arg1 高低各 32 位分别是由复制引擎完成和由 NVK 记录的拷贝与填充次数；COPIES 未启用
或没有拷贝时没有事件 64。事件 65 的 arg0 同为提交序号，arg1 高 32 位是 tgd3d 自己申请并映射的
显存块数，低 32 位是 NVK 申请的显存块数加上为自有显存创建的 VkBuffer 数；MEMORY 未启用或两者
都为零时没有事件 65。事件 66 的 arg0 同为提交序号，arg1 高 32 位是 tgd3d 自己提交的命令块数，低 32 位中
1 表示由 vkQueueSubmit2 提交，2 表示自己提交但 NVK 先做了准备，两者都没有表示 NVK 没有参与；另加 4
表示渲染与呈现共用上下文，加 8 表示这次提交之前让 GPU 等待过分页；没有命令可提交的 Flush 或 Present 排入的
等待不计入之后的提交。SUBMIT 和 CONTEXT 都未启用时，只有等待过分页的提交才有事件 66；没有 runtime 的上下文
时则没有。事件 63 的低 32 位为 0、事件 66 的低 32 位不含 1 和 2 的提交，从录制到提交都没有使用 Vulkan 的命令
缓冲或队列。事件 67 的 arg0 同为提交序号，arg1 高低各 32 位分别是 tgd3d 自己和 NVK 完成的缩放、旋转、转换和
mip 生成次数，每级 mip 计一次；局部清除不计入。BLITS 未启用或没有这类操作时没有事件 67。
同一次绘制可以同时命中多项。按进程和提交核对，避免把编译次数当作帧数。

## 设备移除与恢复

GPU 被移除或复位后，驱动从三处得知：runtime 的回调返回设备移除，NVK 返回 `VK_ERROR_DEVICE_LOST`，
或者 runtime 围栏的映射值变为全 1（不当作完成）。映射值总是一次读出全部 64 位：32 位进程若分两半读，正好遇上
移除时会得到一个像是已经完成的值。此后：

- 经 `pfnSetErrorCb` 报告的，以及 D3D9 和 DXGI 入口返回的，都是文档为这些入口规定的
  `D3DDDIERR_DEVICEREMOVED`，不是 DXGI API 的返回码。发现丢失的那个回调若自己返回了别的移除码，
  该次调用原样返回它，之后的调用用前者；
- 创建设备时发现 GPU 已经不在，同样返回这个码，不报告为内存不足或不支持。文档给 `CreateDevice` 只单独列出了
  `E_OUTOFMEMORY`；对 D3D9 另有总则，内核服务回调返回的错误码必须交还 runtime；
- Vulkan 对分配和映射内存只回答“内存不足”时，先看围栏是否已经表明 GPU 不在，再决定返回哪个码；
- 不再提交命令，不再等待 GPU，也不把 GPU 可能仍在使用的对象拿去重用；
- D3D9 的 `DestroyResource` 若返回错误，意思是资源没有被释放。丢失之后资源照常释放，因此返回 `S_OK`；
- 应用释放全部对象并销毁设备之后，可以在同一适配器对象上新建设备继续工作。

主机上让随机的 D3D9、D3D11 调用在各个时刻失去 GPU，核对返回码、此后没有提交、对象和内存全部归还，
以及随后新建的设备与从未丢失时的绘制、内容和状态一致。NVK 自己的 Windows 内核接口层不在其中，
真实的 Windows 复位过程也还没有验证。

## 内存不足

调用驱动的 runtime 不处理 C++ 异常，所以异常不得离开驱动：会抛出 `std::bad_alloc` 的分配（标准容器、着色器
转译库）都在能够撤销该操作的地方捕获。入口处没有统一的捕获，因为那样只会掩盖做了一半的改动。此后：

- 创建和打开对象的入口返回 `E_OUTOFMEMORY`，已经得到的内存、句柄和 Vulkan 对象全部归还。映射、更新和拷贝
  同样报告内存不足，设备继续可用；
- D3D10 和 D3D11 的绘制、计算、清除、GenerateMips 和 DestroyResource 不允许报告内存不足。能够改走别的路径时照常
  完成，否则放弃设备，报告 `D3DDDIERR_DEVICEREMOVED`；
- D3D9 的绘制等入口返回 `E_OUTOFMEMORY`，该次操作没有进行，设备继续可用；只有已经录制的命令不完整时才放弃设备；
- 释放对象不需要内存。

主机上让驱动自己的分配逐处失败一次，包括会抛出异常的分配，以及转译库、事件和线程的分配：该次调用可以改走别的
路径、返回 `E_OUTOFMEMORY` 或放弃设备，但不得让异常离开驱动，不得把不完整的命令交给 GPU，后面的调用也不得再
为它报错。NVK、标准库内部和视频部分的分配不在其中。

## 垂直同步取样

`tgd3d-display-timing.exe --luid <本轮16位原生LUID> 180`在该适配器唯一的活动输出上
调用`IDXGIOutput::WaitForVBlank`，保存原始QPC和间隔中位数/p95/最大值。第一段不完整
刷新只用于对齐，不参与频率统计；没有Sleep制造的60Hz。工具不创建窗口、提交绘制、
Present或改变显示模式。取样数量30–600，超时只终止本工具。

两次`DwmGetCompositionTimingInfo(NULL,...)`记录合成/提交/显示计数；只有第二次查询
输出文档规定的区间计数。应在物理控制台会话执行，输出同时记录进程session与console
session，不能把SSH服务会话的DWM数据直接归给实屏。CPU时间属于取样线程，
wait调用耗时包含API本身的CPU成本；两者不等于GPU工作时间。

退出0仅表示取样完成。原生同LUID/DWM模块、真实约60Hz、扫描地址锁存、交互期间的呈现
和物理画面仍须结合本轮证据判断。静止桌面可以有60Hz扫描而没有60次新合成，不能为了
计数持续空转。该工具尚未在Switch运行。
参考微软[WaitForVBlank](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgioutput-waitforvblank)
（2024-02-22）、[DwmGetCompositionTimingInfo](https://learn.microsoft.com/en-us/windows/win32/api/dwmapi/nf-dwmapi-dwmgetcompositiontiminginfo)
（2024-02-22）和[DWM_TIMING_INFO](https://learn.microsoft.com/en-us/windows/win32/api/dwmapi/ns-dwmapi-dwm_timing_info)
（2021-04-02），核查日期2026-11-13；不是用文档声明代替硬件测量。

## 验证边界

控制程序覆盖逐提交双向 Fence 和三处故障、DONOTWAIT 映射、42 个常量缓冲槽位、
绑定快照、交换链 view 生命周期、查询池扩展、真实 SM4 转译、非整齐尺寸的共享布局、
E_PENDING paging、独立 owner 销毁、忽略导入的 ICD、Present token/status。
这些测试不执行 GPU，也不模拟“物理上屏成功”。生成的 `tgd3d-vs.spv` / `tgd3d-ps.spv`
及带纹理采样/常量缓冲 13 的 `tgd3d-sample.spv`、含动态循环/CB 索引/裁剪的 `tgd3d-loop.spv`
另用 `spirv-val --target-env vulkan1.3` 检查。

也可把本地应用的独立 SM4.0 VS/PS 容器送入相同生产 DDI，导出转换结果：

```text
tgd3d-contracts.exe --export-dxbc input.dxbc output.spv
spirv-val --target-env vulkan1.3 output.spv
```

此入口检查容器、token 长度和 ISGN/OSGN 签名范围，仅导出前端结果，不运行合成
故障注入用例或加载 GPU 驱动。库函数须先由应用链接为完整程序；ISG1/OSG1、其他
shader model 及阶段不在该入口范围内。应用着色器及其派生产物留在本地，不随仓库发布。

Windows NVK 构建开启 `build-tests` 后，可构建 `nvk-tgd3d-shader-check`，将这些
SPIR-V 送进实际 NVK 描述符 lowering 和 NAK SM53 编码器。例如在控制文件目录运行：

```text
nvk-tgd3d-shader-check.exe vs tgd3d-vs.spv vs
nvk-tgd3d-shader-check.exe ps tgd3d-loop.spv loop
```

输出 `.bin` 和 `.nak.txt`。工具使用 GM20B 编译参数和 tgd3d 的三个普通描述符集合，
通过 NVK 已有的无 nvkmd 分支跳过上传；不枚举适配器、不创建 KMT 设备或提交 GPU 工作。
这是编译接受性检查，不证明指令在硬件上正确执行，也不能排除实际桌面着色器的问题。

ARM64 控制程序需要另行在 Windows 执行；本机 x64/Wine CPU 控制也不能替代它。
2026-11-12（洛杉矶时间）本机 x64/Wine 11.21 执行的 11 项控制输出全部通过，
三个生成的 SPIR-V 均通过 SPIRV-Tools v2026.3 的 Vulkan 1.3 校验。
控制中的 Vulkan dispatch 全部是替身；Wine 初始化时的 MoltenVK 适配器枚举不计作 GPU 测试。
最终文件身份见交付清单。历史 `.87` 离屏、`.158` 短时桌面及后续失败均只作背景，
不计入本后端验收；Code 0、成功链接、mock 通过均不计入原生通过。

现有功能边界：单样本、D3D10.0 DDI。MSAA/resolve、stream output/DrawAuto、
非空 predication、buffer RTV、旋转 DXGI Blt、packed depth/stencil 的 CPU 平面转换
尚未实现。对应入口返回不支持；A8 可通过 R8 swizzle 采样，当前不支持 A8 render target。
这些限制不允许描述为完整 FL10_0 兼容性通过。

## 实机验收顺序

1. 使用统一核对过 hash 的 KMD/UMD/ICD，单独注册 `TegraGpuD3DVk.dll`。
   先确认 DWM 加载了这个模块、NVK LUID 与真实 Tegra 适配器一致，再确认物理屏幕。
   不使用旧的 Zink UMD 注册记录作为 tgd3d 加载证据。
2. 五分钟正确桌面：开窗、移动、缩放、菜单。物理观察、截图和 ETL 分开记录时间。
   任意花屏、冻结或黑屏即本轮实屏失败，停止扩大验收并保留现场证据。
3. 在同一组件组合下验证着色器缓存冷/热启动、重启后命中及画面一致性；用真实VBlank、
   扫描地址锁存和队列回压确认约60Hz呈现，区分CPU/GPU工作和等待。静止桌面按需提交。
4. 在同一原生 LUID 上运行已知像素/共享采样读回；例如
   `tgd3d-runtime-check.exe --luid <16位LUID>`，再使用 `--shared-contract`、
   `--shared-layout`、`--sample`、`--load`。每次保存退出码、输出与组件 hash。
   这不是上屏证明，不能跳过前两步。
5. 确认硬件 1280×720 旋转及物理方向。
6. 用版本匹配的 Vulkan-Tools Win32 `vkcube` 持续呈现，同时记录实际 VBlank/Present
   节拍和丢帧；请求 interval 1 不等于已测得 60 Hz。

ETW provider 为 `{5f0c4c6e-7a0b-4b52-9d3a-2f6d1e8b4a11}`，当前事件version 2，解码保留version 1兼容。
主聊天可用 `logman` 记录后运行 `tgd3d-trace-export.exe trace.etl > trace.jsonl`。
TIMING 事件含 QPC 频率和提交值；导出程序对事件丢失、无匹配事件或格式错误返回失败。
物理帧节拍还需与 KMD 的 latched scanout/VBlank 证据对齐。

## 可选启动限帧

驱动不再把应用请求的立即呈现强制改成 interval 1。游戏的垂直同步设置与
可选 FPS 上限相互独立；桌面、普通应用和游戏仍在各自设置层选择同步策略。
尚不支持的 tearing/MPO 组合继续按原能力拒绝，不虚报新增面板能力。

同目录保留 `tegra-x1-wddm/tools/tgd3d-run.cmd` 和 `Tgd3d-Run.ps1`，例如：

```bat
tgd3d-run.cmd -fps30 "C:\Games\FTEQW\fteqw64.exe" -window
tgd3d-run.cmd -fps60 "C:\Games\FTEQW\fteqw64.exe" -window
tgd3d-run.cmd -fps0  "C:\Games\FTEQW\fteqw64.exe" -window
```

`-fps0` 不限帧；`-fpsN` 支持 1–1000 的可选上限，不保证游戏能达到目标帧率。
启动器以程序所在目录为工作目录，保留后续程序参数和退出码；只在子进程环境中
写入 `TGD3D_MAX_FPS`，不改全局环境，也不把 `-fpsN` 透传给游戏。该设置只影响
使用 tgd3d 的 D3D 设备，不能当成 DXVK/Zink/NVK 或其他驱动的通用限帧器。

每个 tgd3d 设备首次呈现时读取该设置。未设置或值为 0 时，不创建限帧计时器。
启用后，设备自己的呈现调用共用时序；多个交换链使用同一设备时共用该上限。
成功呈现后才等待下一返回时点，因此游戏已发生的同步等待包含在帧周期内。
长暂停会重新建立时序，不连续补发逾期帧。GPU 完成、资源引用和 WFI 不变。
性能测试使用 `-fps0`，同时关闭游戏自身的限帧与垂直同步。

## 后续进入 main

本轮没有修改或推送任何 main 分支，也没有把 main 的 Zink 修正留在本工作树。
`2dca8a30` 的误合并已由 `c31c10a1` 撤销，保留了历史，不做强推。
因此后续**不要直接将包含该撤销的整条历史合并进 main**，否则会撤销主线工作。
在主线审阅仅针对 tgd3d 的实现提交/补丁，并将本实验分支的默认开启提交单独处理；
主线保留 Zink 默认路径。若届时选择整分支合并，应先撤销 `c31c10a1`，恢复当时被移除的
main 变更，再正常同步最新 main 并解决冲突；这一步只在获准合并时进行。合并前后应确认 Zink 源码、当前修正、驱动注册及 KMD 均保留。
这个说明不是现在执行合并或部署的指令。

## 来源与许可证

- `mesa-switch` 固定基线 `0ff52079ca9e9e837ed27eb95a8d239f439a1864`；复用现有
  NVK/NIL/NAK。NIL 的显式线性 row stride 与按 layer 的偏移由 ICD 负责，tgd3d
  不自行实现另一套 GM20B tiling。原有文件的许可证和版权保留。
- `dxbc-spirv` 固定 `bf14419e5fa7eacb817b7b632f03cb61d61bbad7`，SPIRV-Headers
  gitlink 为 `c8ad050fcb29e42a2f57d9f59e97488f465c436d`。
  [上游](https://github.com/doitsujin/dxbc-spirv/tree/bf14419e5fa7eacb817b7b632f03cb61d61bbad7)
  · [保留的 MIT 许可证](third_party/dxbc-spirv.LICENSE)。测试三角形继续使用仓库已有的
  Mesa/apitrace SM4 fixture，没有复制新的外部驱动实现。
- 微软 [GPU signal callback](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_signalsynchronizationobjectfromgpucb)、
  [GPU wait callback](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_waitforsynchronizationobjectfromgpucb)、
  [DXGI Present contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/dxgiddi/ns-dxgiddi-dxgiddicb_present)
  和 [Windows Driver Samples](https://github.com/microsoft/Windows-driver-samples/tree/main/video)
  用于核对 runtime/KMT 句柄、资源和呈现；KMDOD 是 display-only 参考，不提供本 UMD 的 GPU 实现。
- [Vulkan synchronization](https://docs.vulkan.org/spec/latest/chapters/synchronization.html)
  明确区分提交顺序、执行依赖和内存依赖。本实现请求 Vulkan 1.3；仓库 Vulkan-Headers
  为 1.4.354。匹配的 Vulkan-Tools `v1.4.354` 是
  `ec6931a360d89d08f1c7578fa43958fb3829b10a`；参考 Vulkan CTS `vulkan-cts-1.4.7.1`
  是 `0d18b347943e5e843529a05c95220e27fe30c538`。本轮未构建或运行它们，交主线按
  驱动实际声明的 API/扩展选择用例；不能把工具启动作为一致性通过。
- `lfrb/mesa wddm2` 参考固定 `801c9763c6043f0de8408e905a5324eea06d81d7`：
  [移植差异说明](../../../tegra-x1-wddm/docs/PORTING.md#radv-windows-reference)。本轮 GitLab
  原文访问不可用；不把 AMD KMD 的分配/提交私有数据搬进 Tegra 后端。
- [deko3D queue](https://github.com/devkitPro/deko3d/blob/373bfd43d8b2d805fa2eb7d406dbb823032df958/source/dk_queue.cpp)
  用于对照 GM20B 队列/同步方向；其 Horizon nvservices 生命周期不等于 WDDM callback。
- Switchroot 显示参考 `3c40adf1081096bc61a7c1280434c163e7e79b48` 的 `window.c`、
  `dc.c` 用于对照 pitch、更新/激活和 VBlank 读回。GPL-2.0 代码只作硬件参考，未移植。
