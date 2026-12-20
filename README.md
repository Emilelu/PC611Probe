# PC611Probe

SK hynix PC611（`1C5C:1639`，如 HFS512GD9TNI-L2A0B）NVMe 控制器在 macOS 上的 MSI-X 中断兼容修复，独立 kext，不依赖 Lilu，也不接管 NVMe 驱动本身。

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

## 修复方式

高优先级（100000）的 `IOPCIDevice` personality，在 `IONVMeFamily` 之前运行，设置好中断后返回 `nullptr`，NVMe 驱动仍然是苹果原生的 `IONVMeFamily`。

- **macOS 12+（Darwin 21+，`PC611Probe.kext`）**
  - 在读取任何 `IOInterruptControllers` / `IOInterruptSpecifiers` 属性之前直接调用 `configureInterrupts(0x20000, 1, 1, 0)`；属性读取本身会触发 Monterey+ 的惰性 legacy 解析。
  - 如果向量已被解析（`kIOReturnUnsupported`），清掉 `IOPCIDeviceExpansionData::interruptVectorsResolved`（按 Darwin 版本选择偏移：21–23 为 `0x108`，24+ 为 `0x120`）后重试。
  - 重试成功后 `configureInterrupts` 会把新的 MSI-X 条目追加在旧条目之后，仅保留最后一个 controller/specifier 对。
- **macOS 11 Big Sur（Darwin 20，`PC611ProbeLegacy.kext`）**
  - Big Sur 没有 `IOPCIDevice::configureInterrupts`，且 `getNubResources()` 会立即解析 legacy + MSI（PC611 同时暴露 MSI 和 MSI-X，Big Sur 优先选 MSI）。
  - 通过 Big Sur IOPCIFamily 导出的 `IOPCIMessagedInterruptController::allocateDeviceInterrupts` / `deallocateDeviceInterrupts`，释放已有 MSI 分配，把 `IOPCIDeviceExpansionData` 的 MSI 状态改成 MSI-X（`msiMode = 1`，`msiCapability` 指向 MSI-X capability），再重新分配一个 MSI-X 向量；失败时恢复原 MSI 状态。
  - 该路径基于 Apple 开源的 `IOPCIFamily-370.141.1` / `428.120.4` 源码，以及 PC711Probe 在 11.6 上验证过的同构方案（[hrx114514x/PC711Probe](https://github.com/hrx114514x/PC711Probe)）。本机没有 macOS 11 环境，未做真机验证。
- 两个版本都会移除 provider 的 `built-in` 属性作为兜底：若再次 Identify 超时，`FatalHandling` 只终止控制器而不 panic。代价是 NVMe 盘在系统中显示为外部盘；如需保持内置盘显示，请不要启用 Innie 以外的 `built-in` 注入，否则兜底失效（MSI-X 正常时不会触发超时）。

## 目录

```
src/PC611Probe.cpp          共享源码（-DPC611_BIGSUR_BUILD=0/1 构建两个变体）
src/KmodInfo.c              现代 kext 的 kmod_info（com.yg.PC611Probe）
src/KmodInfoLegacy.c        Big Sur kext 的 kmod_info（com.yg.PC611ProbeLegacy）
Info/PC611Probe-Info.plist
Info/PC611ProbeLegacy-Info.plist
scripts/build.sh            在 macOS 上构建并 ad-hoc 签名
```

## 构建（在 macOS 上）

需要 Xcode Command Line Tools：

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
2. 在 `config.plist` 的 `Kernel -> Add` 中加入两条（路径与可执行文件一致）：

| BundlePath | ExecutablePath | MinKernel | MaxKernel | Comment |
|---|---|---|---|---|
| `PC611Probe.kext` | `Contents/MacOS/PC611Probe` | `21.0.0` | 空 | `SK hynix PC611 early MSI-X fix (macOS 12+)` |
| `PC611ProbeLegacy.kext` | `Contents/MacOS/PC611ProbeLegacy` | `20.0.0` | `20.99.99` | `SK hynix PC611 MSI-X reallocation (Big Sur)` |

3. 确保旧的屏蔽项已关闭：`ACPI -> Add` 中 `SSDT-Disable_NVMe_GPP1.aml` 的 `Enabled = false`。
4. 建议关闭 `Innie.kext`（`Kernel -> Add` 中 `Enabled = false`），避免它把 `built-in` 重新加到 NVMe 设备上。
5. 如果 boot-args 里有 `nvme=1` 调试参数可以移除。
6. 修改 config.plist 前先备份。

## 验证

重启后在 macOS 中执行：

```bash
ioreg -r -c IOPCIDevice -l | grep -E "PC611Probe(Darwin|Path|Result|Trimmed|Applied|BigSur)"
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

macOS 11 上预期属性为 `PC611ProbeDarwin = 20`、`PC611ProbePath = "bigsur-msix-realloc"`、`PC611ProbeApplied = Yes`，`PC611ProbeBigSurReallocationResult = 0`。

## 验证状态

- macOS 26.7.4（Darwin 25.6.0，OpenCore 1.0.8，Legion R7000 2020 / Ryzen 7 4800H）：最终版本重启验证通过（`configure-msix` 直接成功、`PC611ProbeTrimmed = No`、`PC611ProbeApplied = Yes`，SK hynix 与 WD 两个 `IONVMeController` 均 registered，硬盘正常挂载）；早期诊断构建另外验证过已解析时清除 `0x120` 标记后重试并裁剪中断数组的路径。
- macOS 12–15：代码路径与 26 相同，偏移来自 Apple 开源的 `IOPCIFamily-484/594/617/664/681` 头文件；无对应系统真机测试。
- macOS 11 Big Sur：按 `IOPCIFamily-370/428` 源码实现，复用 PC711Probe 已验证的 MSI→MSI-X 重分配方案；本机无 macOS 11 环境，未做真机测试。

## 回滚

- 删除或在 `Kernel -> Add` 禁用两个 kext；
- 恢复修改前的 `config.plist` 备份；
- 如需重新屏蔽硬盘，可重新启用 `SSDT-Disable_NVMe_GPP1.aml`。

## 许可

MIT
