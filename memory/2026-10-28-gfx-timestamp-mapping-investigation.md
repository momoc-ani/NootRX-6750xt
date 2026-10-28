# 2026-10-28 GFX timestamp 与映射接口静态核查

## 范围和结论

核查对象是本机 macOS 26.4.1（25E253）的 `/System/Library/Extensions/AMDRadeonX6000.kext/Contents/MacOS/AMDRadeonX6000` x86_64 二进制，以及 2026-10-28 的 GPU reset / kernel panic 记录。使用 `nm -nm` 和 `otool -tV` 按函数符号检查，没有修改驱动代码。

结论：

1. `IAMDHWChannel::mapCmdBuffers` / `unmapCmdBuffers` 是驱动自身报告器正在使用的映射配对接口。映射会调用 `IOAccelSysMemory::lockForCPUAccess`；解映射会调用 `unlockForCPUAccess`。指针只在这段配对生命周期内可用。
2. Apple 的 `writePendingCommandInfoDiagnosisReport` 在映射仍有效时调用驱动自己的命令校验和执行点解析，再生成命令文本，最后解映射。该事实证明驱动报告路径可读自己的映射结果，不证明 NootRX 在钩子中复制任意长度的映射内容安全；旧诊断钩子的页故障是反例。
3. 本机硬件通道的 submitted/completed timestamp 字段及推进路径可静态确认。它们足以观察硬件提交与完成进度是否分离，不需要直接读取最终 PM4 fence 内存才能确认持续停滞。
4. 读取 PM4 `RELEASE_MEM` 的实际目标值不是一般修复的先决条件。只有当候选根因落在该目标的写入、映射可见性或缓存一致性时，它才是直接区分假设的重要证据。GPU hardware timestamp 与命令包中的 RELEASE_MEM 期望值不是同一个字段，当前样本尚未建立它们的一一对应关系。

## 映射接口和报告路径

`IAMDHWChannel::mapCmdBuffers(AMD_COMMAND_BUFFER*, UInt32, AMD_MAPPED_CB*)` 位于二进制偏移 `0x4c886`。反汇编显示：

- 命令缓冲条目按 `0x28` 字节步进；映射前检查命令缓冲内的内存对象及一个标志位。
- 对其 `IOAccelSysMemory` 调用 `lockForCPUAccess(task, 1)`。
- 将返回的 CPU 地址加上命令缓冲条目的映射偏移后，存入 `AMD_MAPPED_CB` 的首个 qword。
- 函数对 count 个条目分别初始化输出；失败条目的首 qword 保持为 0。

对应 `unmapCmdBuffers` 位于 `0x4c900`：对非空映射条目调用 `IOAccelSysMemory::unlockForCPUAccess(task)`，然后清零映射首 qword。由此可确认首 qword 是映射结果，且调用方必须在 unmap 前结束读取。

Apple 的 `AMDAccelChannel::writePendingCommandInfoDiagnosisReport` 位于 `0xce80`：

1. 对 `AMD_COMMAND_BUFFER + 0x10` 输出 GPU 地址，对 `+0x4` 输出大小。
2. 在 `0xcf2b` 调用 `mapCmdBuffers(commandBuffer, 1, mapped)`，随后从 `mapped[0]` 取 CPU 地址。
3. 以该地址调用驱动内部的内容校验路径，并调用执行点查找路径；执行点结果随后用于报告输出。
4. 报告器读取命令 dword 生成有限文本，最后在 `0xd2d6` 调用 `unmapCmdBuffers`。

因此“怎样找安全映射接口”的可复用判据是：在目标 OS 的实际驱动中找一个真实调用点，逐条确认映射 API、输出布局、读者、解映射位置、所有错误分支及对象生命周期。只找到函数名、内核高地址或返回的非空指针都不够。

此前的 `mapCmdBuffers` hook 虽然命中了这个接口，但它在 wrapper 中自行遍历映射数据并在 `storeCommandCapture` 复制；`Kernel-2026-10-28-160506.panic` 与 `Kernel-2026-10-28-161315.panic` 的栈都落在该读取链，RIP 对应 `words[index]` 读取。应将其作为“NootRX 这条读取路径不安全”的直接证据，不能用 Apple 报告器正常使用映射 API 来为旧 hook 背书。

## submitted / completed timestamp

`AMDHWChannel::submitCommandBuffer(AMD_SUBMIT_COMMAND_BUFFER_INFO*)` 位于 `0x4b58a`：

- 读取 `info + 0x18` 的硬件 timestamp。
- 将该值写入 channel 对象 `this + 0x80` 作为 submitted 锚点。
- 调用底层提交路径；之后可能等待底层返回的硬件 timestamp。
- 等待通过 `AMDHWChannel::waitForHwStamp` 检查 `this + 0x84`，并由 `checkForHwStamp` 对该 completed 值作有符号序关系比较。

`timeStampInterruptCallback(OSObject*, void*)` 位于 `0x4bb26`：比较 `this + 0x80` 与 `this + 0x84`，相等时直接返回；不等时调用 `timestampUpdated()`。在该函数的一个分支中，驱动从 `this + 0xc0` 指向的 timestamp 存储读取 32 位值并写回 `this + 0x84`；另一个分支把完成更新交给 scheduler。它能作为已有完成进度回调观察点，不需要新增 GPU VA 解引用。

这些是本机 Tahoe 25E253 二进制的字段/控制流证据，不应跨 macOS build 直接假设偏移不变。

## 已有故障样本能支持什么

### 10:27:22，EOP 等待

`Kernel_2026-10-28-102722_Mac-Pro.gpuRestart` 中，GFX `CompletedTS=0xf510b`、`SubmittedTS=0xf510f`；pending 为 `0xf510c`。报告的当前 IB 已消费 `0x460` dword、还剩 `0xe80`，连续快照位置不变，CP 状态归类为 EOP 等待。报告展示窗口从 `0x3da` 附近开始，未提供当前 IB 的 `0..0x460` 完整内容或一个与该 pending TS 证明绑定的 fence 地址/值。因此目前可判断提交未完成和 CP 等待状态，不能指出最早未完成包。

### 15:00:54，coherency / surface-sync 等待

`Kernel_2026-10-28-150054_Mac-Pro.gpuRestart` 中，报告字段为 GFX `CompletedTS=0x63076e`、`SubmittedTS=0x630772`，另列 `PendingTS=0x63076f`。当前命令捕获记录了一个 `RELEASE_MEM`：IB 偏移 `0xcf`、GPU 目标地址 `0x400296000`、期望值 `0x112c978f`，实际值为 unavailable。这个包是当前捕获缓冲里的候选同步命令，但尚未证明它等于 pending HW TS 的完成写入，也未证明其为最早未完成依赖。CPU 实际值仍不可用。

该报告中 CP 已报 IB `ConsumedSize=0x1e0`、`RemainSize=0`，而 GPU hardware TS 仍落后。它提醒我们：至少有一种样本不能简单描述成“CP 卡在 IB 内的某条包”。

### 两类样本的共同与差异

- 共同：GFX 的硬件完成 TS 落后于提交/pending；GPU reset 前 CP/图形流水线出现持续等待；现有 VM protection fault / RSMU timeout 记录没有给出对应错误。
- 差异：10:27 是 EOP 等待且 IB 消费停在 `0x460`；15:00 是 coherency/surface-sync 类等待且报告时 IB 已消费完。
- 因而证据支持“GFX 完成链停滞”这一共同现象，不支持某一个固定 PM4 包、某个 fence 地址或某一应用操作就是两类样本的共同根因。
- Kernel panic 与 GPU reset 必须分开：16:05、16:13 栈是诊断代码读取映射内容导致的 kernel page fault，不是原始 GPU hang 的根因证据。

## 修复是否必须读取最终 fence

不必须。应区分三个目标：

| 目标 | 最终 fence 实际值是否必要 |
|---|---|
| 证明 GFX 完成停滞、提交与完成 TS 分离 | 不需要；已有 TS 回调/字段和安全进度采样可做 |
| 分类 CP 停在 EOP、coherency/surface-sync 或 IB 消费后的阶段 | 不需要读 fence 实际值；需要稳定、跨样本一致的寄存器/队列证据 |
| 证明某个具体 fence 写入失败、可见性错误或目标地址映射问题 | 通常需要该 fence 的可信写入/读取证据，但必须经 owning task 的有效映射和正确锁/缓存同步生命周期；不能把 GPU VA 当 CPU 指针 |

所以可以在没有最终 fence 值时修复一个由其他直接证据定位的根因，例如已证实的提交顺序、上下文状态或图形管线等待条件；但当前 A/B 两种等待形态仍只定位到“完成链停滞”，距离选择并验证某个具体修复还缺首个异常依赖/条件。若后续假设专门指向 `RELEASE_MEM` 目标可见性，再单独证明 owning task 的映射和同步 API 后补读取；在那之前继续读取 fence 不应成为诊断版的必需项。

## 当前工作区与运行状态边界

Git 在 `gfx-kiq-root-cause` 分支的 `ee02872` 已删除 `mapCmdBuffers` hook 和命令内容复制路径。`Kernel-2026-10-28-161315.panic` 时间为 16:13:15，早于 `ee02872` 在 16:35 的提交；它说明该修复针对的正是已发生的诊断 panic，不能拿这份旧 panic 判断 `ee02872` 在 EFI 上是否已生效。当前 EFI 未挂载时，仍无法核实实际安装版本；这由观察中的第 1 项继续确认。

## 静态证据位置

- 系统二进制：`/System/Library/Extensions/AMDRadeonX6000.kext/Contents/MacOS/AMDRadeonX6000`。
- `mapCmdBuffers` / `unmapCmdBuffers`：符号偏移 `0x4c886` / `0x4c900`。
- `submitCommandBuffer`：符号偏移 `0x4b58a`。
- `timeStampInterruptCallback`：符号偏移 `0x4bb26`。
- `writePendingCommandInfoDiagnosisReport`：符号偏移 `0xce80`。
- panic 记录：`/Users/momoc/Desktop/NootRX-diagnostics/reports/Kernel-2026-10-28-160506.panic`、`/Users/momoc/Desktop/NootRX-diagnostics/reports/Kernel-2026-10-28-161315.panic`。
- GPU reset 记录：`/Users/momoc/Desktop/NootRX-diagnostics/reports/Kernel_2026-10-28-102722_Mac-Pro.gpuRestart`、`/Users/momoc/Desktop/NootRX-diagnostics/reports/Kernel_2026-10-28-150054_Mac-Pro.gpuRestart`。
