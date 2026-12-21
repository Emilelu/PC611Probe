# PC611Probe

SK hynix PC611（`1C5C:1639`，如 HFS512GD9TNI-L2A0B）NVMe 控制器在 macOS 上的 MSI-X 中断兼容修复。Apple 的 `IONVMeFamily` 仍然是真正的 NVMe 驱动，本 kext 只负责在它之前把中断配置正确。

## 问题

在 macOS 26.7.4（Darwin 25.6.0）上重新启用被 SSDT 屏蔽的 PC611 后，开机偶发或必现：

```
nvme: ". Command timeout. Identify. fBuiltIn=1 ...
IONVMeController.cpp:5848
```

根因不是盘本身，而是中断分配时序：

- `IOPCIFamily` 在 `IONVMeFamily::CreateDeviceInterrupt()` 之前就已经把该设备的 `IOInterruptSpecifiers` 解析成了 legacy / MSI。
- 随后 `IONVMeFamily` 调用 `IOPCIDevice::configureInterrupts(MSI-X, 1, 1, 0)`，因为 `interruptVectorsResolved` 已置位而返回 `kIOReturnUnsupported`。
- 驱动扫描中断源时绑定到了旧的 MSI 条目，MSI-X 队列的 Identify 完成中断永远收不到，约 75 秒后 `FatalHandling` 超时。
- 当 provider 带 `built-in` 属性时，`FatalHandling` 直接 panic；没有该属性时只终止控制器。

PC711Probe 在 PC711 / BC711 / BC511 / PM991 上验证过同一类故障。

## 修复方式

### macOS 12+（Darwin 21+，`PC611Probe.kext`）

- 高优先级（100000）的 `PC611EarlyMSIX` personality，在 `IONVMeFamily` 之前运行：
  - 在读取任何 `IOInterruptControllers` / `IOInterruptSpecifiers` 属性之前直接调用 `configureInterrupts(0x20000, 1, 1, 0)`；属性读取本身会触发 Monterey+ 的惰性 legacy 解析。
  - 如果向量已被解析（`kIOReturnUnsupported`），清掉 `IOPCIDeviceExpansionData::interruptVectorsResolved`（按 Darwin 版本选择偏移：21–23 为 `0x108`，24+ 为 `0x120`）后重试。
  - 重试成功后 `configureInterrupts` 会把新的 MSI-X 条目追加在旧条目之后，仅保留最后一个 controller/specifier 对。
- Lilu 运行时后备（Darwin 21+，含 25）：路由 `IONVMeController::CreateDeviceInterrupt`。如果早期 probe 没有成功（或 personality 未命中），在创建中断源之前由路由再次请求 MSI-X，并再次移除 `built-in`。Darwin 23–24 还会清除控制器偏移 `0x191` 的 `0x10`（旧 MSI-X 特殊路径选择位）；Darwin 25 已移除该旧路径，25 上不改 `0x191`。macOS 26 的 `CreateDeviceInterrupt` 本身也会调用 `configureInterrupts(0x20000,1,1,0)`，所以路由是在它之前把已经被 IOPCIFamily 标记为 resolved 的状态抢回来。
- Darwin 25 安全网：如果运行时路由命中时 `CheckProviderProperties` 已经把控制器偏移 `0x190` 的 `0x10`（fBuiltIn）置位，路由会在调用原 CreateDeviceInterrupt 前清除它并记录 `PC611ProbeBuiltInFlagBefore/After`，同时在 verbose 屏幕打印 `PC611Probe: route target applied=... builtin=...`；这样即使 MSI-X 仍然失败，也只会终止控制器而不会 panic。
- 早期 probe 和运行时路由都会用 `IOLog` 输出 `PC611Probe: ...` 行，便于在 `log show` 或 verbose 启动画面确认是哪条路径生效。
- 失败启动的持久化诊断：通过 Lilu `NVStorage` 把当前启动阶段写入 NVRAM 变量 `PC611ProbeState`（`I d25` = 路由安装、`E d25 r0 a1` = 早期 probe、`R d25 a1 b00>00` = 路由命中），并把上一轮状态保存在 `PC611ProbePrev`。启动卡住/失败后下次进入系统可用 `nvram -p | grep PC611Probe` 读取，不依赖屏幕照片。
- 该运行时路由和 Big Sur 重分配思路来自 [hrx114514x/PC711Probe](https://github.com/hrx114514x/PC711Probe)（PolyForm Noncommercial 1.0.0），详见 `THIRD_PARTY_NOTICES.md`。
- 需要 Lilu 1.6.1+，且 Lilu 需先于本 kext 加载。可用启动参数 `-pc611poff` 关闭，`-pc611pdbg` 打开调试日志。

### macOS 11 Big Sur（Darwin 20，`PC611ProbeLegacy.kext`）

- Big Sur 没有 `IOPCIDevice::configureInterrupts`，且 `getNubResources()` 会立即解析 legacy + MSI（PC611 同时暴露 MSI 和 MSI-X，Big Sur 优先选 MSI）。
- 通过 Big Sur IOPCIFamily 导出的 `IOPCIMessagedInterruptController::allocateDeviceInterrupts` / `deallocateDeviceInterrupts`，释放已有 MSI 分配，把 `IOPCIDeviceExpansionData` 的 MSI 状态改成 MSI-X（`msiMode = 1`，`msiCapability` 指向 MSI-X capability），再重新分配一个 MSI-X 向量；失败时恢复原 MSI 状态。
- 该版本不依赖 Lilu，只匹配 Darwin 20。
- 该路径基于 Apple 开源的 `IOPCIFamily-370.141.1` / `428.120.4` 源码，以及 PC711Probe 在 11.6 上验证过的同构方案。本机没有 macOS 11 环境，未做真机验证。

### 两个版本共同点

- 只匹配 `1C5C:1639`，不影响其他 NVMe（包括同机的 WD SN570）。
- 都会移除 provider 的 `built-in` 属性作为兜底：若再次 Identify 超时，`FatalHandling` 只终止控制器而不 panic。代价是 NVMe 盘在系统中显示为外部盘；如需保持内置盘显示，请不要启用 Innie 以外的 `built-in` 注入，否则兜底失效（MSI-X 正常时不会触发超时）。
- personality 只观察并返回 `nullptr`，不接管设备。

## 目录

```
src/PC611Probe.cpp              共享源码（-DPC611_BIGSUR_BUILD=0/1 构建两个变体）
src/KmodInfo.c                  现代 kext 的 kmod_info（com.emilelu.PC611Probe）
src/KmodInfoLegacy.c            Big Sur kext 的 kmod_info（com.emilelu.PC611ProbeLegacy）
Info/PC611Probe-Info.plist
Info/PC611ProbeLegacy-Info.plist
Vendor/Lilu/                    Lilu 插件头文件与 plugin_start.cpp（BSD-3-Clause）
scripts/build.sh                在 macOS 上构建并 ad-hoc 签名
THIRD_PARTY_NOTICES.md          第三方归属与许可说明
LICENSE                         PolyForm Noncommercial 1.0.0
```

## 构建（在 macOS 上）

需要 Xcode Command Line Tools 和已安装的 Lilu（仅构建时需要头文件，已随仓库提供）：

```bash
bash scripts/build.sh
```

产物：

```
build/PC611Probe.kext
build/PC611ProbeLegacy.kext
```

## OpenCore 安装

1. 把 `build/PC611Probe.kext` 和 `build/PC611ProbeLegacy.kext` 复制到 `EFI/OC/Kexts/`。
2. 确保 Lilu 1.6.1+ 已安装并先于 PC611Probe 加载。
3. 在 `config.plist` 的 `Kernel -> Add` 中加入两条：

| BundlePath | ExecutablePath | MinKernel | MaxKernel | Comment |
|---|---|---|---|---|
| `PC611Probe.kext` | `Contents/MacOS/PC611Probe` | `21.0.0` | 空 | `SK hynix PC611 early MSI-X fix (macOS 12+)` |
| `PC611ProbeLegacy.kext` | `Contents/MacOS/PC611ProbeLegacy` | `20.0.0` | `20.99.99` | `SK hynix PC611 MSI-X reallocation (Big Sur)` |

4. 确保旧的屏蔽项已关闭：`ACPI -> Add` 中 `SSDT-Disable_NVMe_GPP1.aml` 的 `Enabled = false`。
5. 建议关闭 `Innie.kext`（`Kernel -> Add` 中 `Enabled = false`），避免它把 `built-in` 重新加到 NVMe 设备上。
6. 如果 boot-args 里有 `nvme=1` 调试参数可以移除。
7. 修改 config.plist 前先备份。

## 验证

重启后在 macOS 中执行：

```bash
ioreg -r -c IOPCIDevice -l | grep -E "PC611Probe(Darwin|Path|Result|Trimmed|Applied|Route|LegacyFlag|EventSource|BigSur)"
diskutil list
ls -lt /Library/Logs/DiagnosticReports/*.panic
```

macOS 26.7.4 上预期看到：

```
"PC611ProbeDarwin" = 25
"PC611ProbePath" = "configure-msix"
"PC611ProbeResult" = 0
"PC611ProbeTrimmed" = No
"PC611ProbeApplied" = Yes
```

并且 `diskutil list` 中能看到 `SKHynix_HFS512GD9TNI-L2A0B`，`IONVMeController` 为 registered，不产生新的 panic 报告。

macOS 11 上预期属性为 `PC611ProbeDarwin = 20`、`PC611ProbePath = "bigsur-msix-realloc"`、`PC611ProbeApplied = Yes`，`PC611ProbeBigSurAllocationResult = 0`。

## 验证状态

- macOS 26.7.4（Darwin 25.6.0，OpenCore 1.0.8，Legion R7000 2020 / Ryzen 7 4800H）：1.1.0（仅早期 probe，无 Lilu）多次重启验证通过。
- 1.2.8（Darwin 25 运行时后备 + 诊断日志）已在另一台 macOS 26.7.3（Darwin 25.6.0，Samsung PM981 启动盘）上构建并启动验证：`com.emilelu.PC611Probe 1.2.8` 正常加载、依赖 Lilu 1.7.3 解析成功、NVMe 启动盘正常、无新增 panic；该机没有 PC611，1639 路径未触发。运行时路由是否在 Darwin 25 命中可通过 ioreg 中 PC611Probe 节点的 `PC611ProbeRouteInstalled` / `PC611ProbeRouteHits` 属性确认（1.2.8 加入）。
- macOS 12–15：代码路径与 26 相同，偏移来自 Apple 开源的 `IOPCIFamily-484/594/617/664/681` 头文件；运行时后备沿用 PC711Probe 在 11–15 上验证过的机制；无对应系统真机测试。
- macOS 11 Big Sur：按 `IOPCIFamily-370/428` 源码实现，复用 PC711Probe 已验证的 MSI→MSI-X 重分配方案；本机无 macOS 11 环境，未做真机测试。
- 长期稳定性（连续冷启动、睡眠唤醒、持续读写）尚未做；PC711Probe 时期在旧系统上 Force 版偶发 panic 的现象，可能与 Force 对全部 NVMe 生效及旧系统差异有关，本 kext 只匹配 1639。

## 回滚

- 删除或在 `Kernel -> Add` 禁用两个 kext；
- 恢复修改前的 `config.plist` 备份；
- 如需重新屏蔽硬盘，可重新启用 `SSDT-Disable_NVMe_GPP1.aml`。

## 许可

PolyForm Noncommercial 1.0.0。见 `LICENSE` 和 `THIRD_PARTY_NOTICES.md`。
