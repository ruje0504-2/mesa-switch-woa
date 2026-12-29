# .158 + tgd3d 启动包

当前实机使用已验收组件的永久原生开机许可。新组件先使用一次性许可。已知故障、日常绕行范围和当前组件哈希由仓库保存。[开放故障登记表](../../docs/open-faults.json) · [已验收组件](../../docs/graphics-baseline.json)

## 基线选择与永久许可

在仓库根目录运行 `pwsh -File tegra-x1-wddm/tools/Select-GraphicsBaseline.ps1 -Action CheckLedger` 可检查故障记录、历史和证据链接。用 `python3 tegra-x1-wddm/tools/check_graphics_baseline_push.py --install` 安装本地推送检查。它检查即将推送的提交，普通源码和实测记录仍可独立提交。GitHub 的 Switch 专用工作流会在拉取请求和推送时复核。

使用 `python3 tegra-x1-wddm/tools/package_graphics_policy.py --out <输出目录>` 从当前仓库打包策略。将包传到 Switch 后，用管理员 PowerShell 运行包内的 `Install-GraphicsBootPolicy.ps1 -ManifestSha256 <打包返回的哈希>`。安装器在 Program Files 保存按哈希验证的只读快照并切换活动指针。日常入口为 `C:\Program Files\SwitchWOA-GpuBoot\Native-Boot.ps1`。`Disarm` 撤销许可，`Trial` 只准下一次启动，`Restore` 按设备上先前验收的目录和完整哈希恢复。

在已有永久许可的设备上，首次安装会核对原许可、组件、Code 0 和正在运行的 DWM。用新入口恢复当前已验收包并读回许可后，再运行同一安装命令并加 `-RetireLegacy`。已核对哈希的旧入口保存在 `retired-policy-source`，原命令路径退出使用。后续试用与恢复脚本指向新入口。

新基线的验收 JSON 须列出 `base_commit`、`source_commit`、该 Git 范围的 `changed_paths`、`change_kind`、组件目录和完整哈希。`trial` 记录一次性许可、Code 0、外接电源、开机记录号和实际加载组件。`system_log` 记录有覆盖的系统日志区间、启动记录、异常事件和每次重启的解释。`cases` 记录专项实机结果和前后开机记录。每条用例和重启解释附上相对于该验收文件的证据文件名及 SHA-256。格式样例和拒绝用例见[门槛测试](tests/Test-BaselinePromotion.ps1)。

校验新候选用 `Select-GraphicsBaseline.ps1 -Action Check -Qualification <仓库内验收文件>`。有开放故障时，独立修复还需在登记表的 `independent_qualifications` 中绑定该验收文件的 SHA-256，并逐项给出与开放故障路径独立的理由和实机用例哈希。实机上给新组件永久许可用 `-Mode Accept -Directory <目录> -VerifiedKmd <哈希> -VerifiedUmd <分发 DLL 哈希> -VerifiedIcd <哈希> -Qualification <验收文件> -LedgerSha256 <仓库故障表哈希>`。入口会再核对活动策略、完整组件、实际 DWM、一次性启动记录和系统事件，检查通过后才写许可。

在仓库用 `-Action Select` 和同一验收文件更新基线记录。提交选择结果和实机证据后，`-Action Publish` 会再次校验将要推送的源码和数据。已确认根因的呈现修复可沿用旧基线已有的开放故障。用 `verified-fix` 绑定该修复的销案证据、同次候选启动的三次原场景验收和一个独立的正常路径对照。在故障表的 `baseline_comparisons` 中登记本次验收哈希、修复前的仓库提交、当时已开放的故障编号，以及旧基线验收文件和原有正常路径用例的哈希。设备端将旧基线验收文件作为 `previous-qualification.json` 随新回执传入。已在仓库选定的同一份组件可在之后的一次性启动上激活。设备核对原验收哈希、当前实际加载的组件、外接电源、Code 0 和本次许可后的完整启动记录，分别保存功能验收和实际激活的启动号。新增故障或候选验收期间的异常关机阻止该次晋升。其他呈现候选继续按其对应的开放故障和独立验收检查。涉及 x64 或 x86 用户态组件更新，在本次候选启动的相应用例中用 `loaded_components` 记录进程实际加载的模块哈希。已验收包可按原始哈希恢复。

## 当前缓存更新

2026-11-14已在活动`.158`组合上接入shader-object磁盘缓存，双向GPU Fence开启。
完整当前组件和验证范围见[交接记录](../../docs/TGD3D_COLD_BOOT_HANDOFF_20261113.md)。

`Update-ShaderCache.ps1 -CandidateDirectory <目录> -Restart`仅用于该次缓存专用UMD
更新。候选目录需包含`update.json`、ARM64 UMD、配套控制程序、同候选的原生CPU控制
结果`controls-state.json`，以及两个更新/恢复脚本。清单固定更新前的目录和组件哈希，
不接受任意版本。更新器复制已有受保护包到新目录，替换UMD及配套控制程序，保留KMD、
ICD、恢复文件和平台设置；切换注册及登录任务，下一次重启生效，不覆盖已映射DLL。

缓存使用当前令牌的LocalAppData下`mesa_shader_cache_win32-*`目录，每个缓存目录
上限128MiB；这是磁盘容量，不占用512MiB GPU预算。缓存命中仍在当前VkDevice上
重建shader object，不跨设备复用句柄。DXBC→SPIR-V转换仍会执行；缓存主要节省NVK/NAK
编译。源码已有缓存不代表旧冻结UMD已启用，构建必须同时包含缓存源码及
`ENABLE_SHADER_CACHE`后端。

本轮需要撤回时，在**新包目录**以管理员身份运行`Restore-ShaderCache.ps1 -Restart`。
它恢复保存的旧UMD/ICD注册、包目录和登录任务，重启后加载旧UMD；保留原`.158` KMD、
ICD二进制和频率，不安装`.59`。恢复入口与更新后的实际路径写入交接记录。
脚本及哈希核对通过；未为验证恢复工具而额外回退、重启或重复安装。

## 历史冷启动诊断包

本包使用清单中指定的 `.158` KMD 和配套 ARM64 NVK ICD。
`shader-output-bit14-native-boot` 变体在冻结 `.158` 上只移植 bit14 修复及显式
持久原生启动门控；附带原签名 KMD 的恢复文件。UMD为CPU同步对照版，双向GPU
Fence桥接仍屏蔽。该组合用于用户测试，稳定性尚未验收通过。

1. 当前应为已安装的 `.158 / Code43` 门控桌面，以管理员身份运行 `INSTALL.cmd`。
2. 清单 `startup_mode: native-boot` 通过下一次受控重启试用候选。后续启动按上方基线门槛授予永久许可。
3. 不会自动开测试窗口、采集Dump、回退`.59`或重启Windows。CPU、风扇和睡眠设置保持。

旧 `logon-default` 包仍在登录后约5秒启用，不属于直接原生开机模式。
此前使用一次性许可加启动任务续写的方案已被替换；不能用于持久原生启动验收。

需要恢复时，以管理员身份运行 `RESTORE.cmd`。它先关闭自动任务、清除
`AllowNativeBoot` 与测试许可；如原生 GPU 正在运行，会提示手动重启。
重启后再运行一次，恢复原签名 `.158` 并保持启动门控关闭，不热切换活动GPU，
不安装`.59`。完整组件来源和SHA256见 `trial-components.json`。

`shader-output-bit14-gpu460` 是GPU460.8MHz的电源对照，初始使用登录后启用。
它保留800mV固定下限，CPU及UMD/ICD不由KMD修改；内存1600MHz通过WinX/Hekate
启动配置设置。安装前必须关闭当前自动启用任务并重启到`.158 / Code43`，不在
原生桌面上热切换KMD。启动参数中的`BootGpuMeasuredKhz`来自启动时硬件计数器，
`BootGpuRailUv`为启动时PMIC设定回读，不代表负载瞬态电压。
按用户指定顺序，桌面测试通过后才将同一组合切换为`native-boot`，进行冷启动测试。
`Native-Boot.ps1`可在匹配的活动`.158`上配置下一次启动并停用登录任务，不重启显卡。

该对照包的`RESTORE.cmd`恢复带bit14的729.6MHz基线SYS（SHA256以`c629328e`开头），
不是更早的原始`.158`。恢复后先保持门控桌面；需要恢复原来的登录后tgd3d启动时，
从原基线包运行`Install-Default.ps1 -Prepared`，再按其提示启用。

## 32 位 D3D11 和 GM20B 时间戳

使用同一个 x86 UMD 提供 DX9、DX10 和 DX11 时，Windows 的
[版本 11 DDI 注册规则](https://learn.microsoft.com/windows-hardware/drivers/display/enabling-support-for-the-direct3d-version-11-ddi)
要求按顺序列出三个入口。旧包默认只用第一个入口。对已跟踪两份私有 x86 DLL 且导出
`OpenAdapter`、`OpenAdapter10`、`OpenAdapter10_2` 的包，可在打包策略时加
`--wow-d3d11`。这会在策略清单里绑定所选目录和 x86 UMD、ICD 的 SHA-256。
同时保留原策略和原注册值供恢复。打包和安装策略本身均不修改注册表。

在安装器现有的注册阶段，从已校验的策略快照读取 `WowD3D11`。用
`[string[]]@(Get-SwitchPrivateX86DriverNames $Directory $privateLive $policy.WowD3D11)`
生成 `UserModeDriverNameWow` 的 `REG_MULTI_SZ`。其中 `$privateLive` 由
`Get-SwitchInstalledProfile` 对该包的两份私有 x86 DLL 计算得出。仅对跟踪了这两份
DLL 的包写入，核对读回值。不要填充 DX12 项。使用一次性许可重启后，通过
`kmt_umd_names.c` 的 x86 版本确认 DX9、DX10、DX11 都命中同一 x86 路径。
切回旧包时还原其策略和注册值，再按原流程恢复。该选项不改变 Vulkan 或原生 D3D 的注册。

在设备上分别运行 x86、x64、ARM64 的 `d3d11_timestamp.cpp` 测试程序。使用对应目标的
LLVM-MinGW C++ 编译器，参数为 `-std=c++17 -D_WIN32_WINNT=0x0a00 -static -ld3d11 -luser32 -ldxguid`，
链接库放在源文件之后。每个客户端会用同一组时间戳查询测量三次清屏和拷贝，要求时间戳递增、
时钟连续、像素读回正确。查询失败时的设备移除会使后续界面资源创建失败，排查时先看
`CreateQuery` 和 `GetDeviceRemovedReason`。此测试不验收实屏或跑分。

注册方式也是验收条件。三槽包在试启动书签、验收材料的 `trial` 和设备回执中都记录
`wow_d3d11: true`。旧记录缺省为单槽。即使 DLL 未变，切换方式也要重新试启动并提交验收材料。
三槽验收须有同一次启动中的 `client_abi` 为 `x86`、`graphics_api` 为 `D3D11` 的通过用例，
同时核对两份私有 DLL 的加载散列、画面输出及正常退出。已有的单槽和三槽恢复记录分别保存，
回退时使用匹配的策略。早期三槽试验包若没有该标记，保留其原始恢复策略，升级时重新验证。

重建 x86 NVK 时也应包含 GM20B 时间戳支持。回归程序要求功能级别 11_0 和 tgd3d 的
1 GHz 查询频率，并以主机性能计数器的提交前、回读后采样约束两次 GPU 计数的时间差。
至少一组主机时间上下界之比须在 1.25 以内，超出时应先排除主机或 GPU 忙碌的影响。

## Direct3D 11 feature levels

On a qualifying NVK adapter, tgd3d offers FL 11_1 by default to desktop
components and applications. The D3D runtime still chooses from the feature
levels the client requests. A client requesting only 11_0 stays at 11_0.

For a compatibility test, set `TGD3D_FL11_1_APPLICATION=0` in that process
before opening the adapter. Remove the variable to restore the default.
An explicit `1` also requests the default capability checks. Other values,
including an empty string, keep the conservative 11_0 cap. DDI version
negotiation and the kernel driver's WDDM version are unchanged.
