# vtd-dma-guard

基于 **Intel VT-d** 的 Windows x64 实验性 DMA 隔离与 **4KB 页级**读写拦截工具，基于 `Hypervisor From Scratch (Part 7)` 扩展实现，附带交互式控制台测试端，用于验证不可信 PCIe 设备的 DMA 阻断与故障捕获。<img width="1016" height="780" alt="7$$M2M5{S{Q7A9`7%HA_LYI" src="https://github.com/user-attachments/assets/cb878fa3-3c19-4afd-87cf-7b7f37241e45" />
<img width="1012" height="841" alt="8`((%HL2Q~M0UT)7TAK)PJ0" src="https://github.com/user-attachments/assets/4780eb8f-6389-4283-9017-25edecbda50a" />
<img width="1652" height="902" alt="CV6X)T073ADL~X0}5$SOM J" src="https://github.com/user-attachments/assets/55338341-c0ee-4169-9840-74fc76433db1" />


> **免责声明**：本项目仅供安全研究、技术学习与授权环境下的防御性验证使用。驱动运行于内核态（Ring 0），操作不当可能导致蓝屏（如 `0xE6`）或数据丢失，且测试需临时关闭部分系统安全机制。请仅在独立测试机上使用，完整条款见 [LICENSE / 免责说明](#免责声明)。

## 核心功能

* **只读硬件探测**：驱动加载时解析 ACPI DMAR / DRHD 表与寄存器状态（`GSTS`、`RTADDR`、`FECTL`），默认不修改硬件表项。
* **无损表结构接管**：首次操作时懒加载初始化，完整克隆系统原始根表与目标总线上下文表，仅将目标设备切入 4 级 **512GB 1:1 恒等映射 SLPT**（`DID=1`），其余设备保持默认直通（`DID=0`）。
* **4KB 粒度 DMA 读写拦截**：按需执行 `1GB → 2MB → 4KB` 拆页，将指定物理页权限清零（`R=0, W=0`），并通过 Queued Invalidation（QI）队列执行全局/按页刷新。
* **故障中断屏蔽与防蓝屏**：接管期间置位 `FECTL.IM=1`（保留 `FPD=0`），避免拦截后触发 Windows `DRIVER_VERIFIER_DMA_VIOLATION (0xE6)` 蓝屏；卸载/回滚前先清零残留故障，再安全还原 `FECTL`。
* **用户态直显故障与测试页校验**：内置 4KB 特征测试页（魔数 `"VTD_CANARY_TEST_2026!"`），`VtdTool.exe` 可直接通过 IOCTL 读取并展示 `FRCD` 故障详情（源设备 BDF、读/写类型、原因码 `0x06`/`0x05`、物理地址）与内存完整性校验结果。
* **交互式菜单 & 安全回滚**：提供 `[1]–[9]` 数字菜单（切换设备、挂载、分配/校验测试页、封锁、查故障、一键自检、回滚、PA/PFN 换算），支持随时切回原始 `RTADDR` 并释放自建页表。

## 组件说明

| 文件 | 编译配置 | 说明 |
| :--- | :--- | :--- |
| `MyHypervisorDriver.sys` | Debug x64（需测试签名） | 内核驱动，创建控制设备 `\\.\MyVtdDevice`，提供 IOCTL `0x901–0x906` 接口 |
| `VtdTool.exe` | Release x64（静态链接 `/MT`） | 交互式控制台测试端，无需目标机安装 VS 调试运行库 |

### IOCTL 接口概览

* `0x901` (`ATTACH_BDF`)：初始化引擎并将目标 BDF 挂载至 1:1 SLPT
* `0x902` (`PROTECT_PA`)：拆分页表并封锁指定 4KB 物理页的 DMA 读写
* `0x903` (`DUMP_FAULTS`)：读取 `FSTS` / `FRCD` 拦截记录回传用户态并 W1C 清零
* `0x904` (`RESTORE`)：回滚原始根表、恢复 `FECTL` 并释放自建页表
* `0x905` (`ALLOC_TEST_PAGE`)：分配/重置带魔数的 4KB 连续物理测试页并返回 `PA`
* `0x906` (`CHECK_TEST_PAGE`)：校验测试页头部魔数与填充区完整性

## 环境要求

* **平台**：Windows 11 x64 + 支持 Intel VT-d 的平台（已在 ASUS Z790 + i5-13600KF / Win11 26200 实测通过 PCILeech 读写拦截闭环）
* **BIOS**：启用 **Intel VT-d**，关闭 **Secure Boot**（关闭前请先检查并暂停 BitLocker）
* **系统**：关闭 **内存完整性（HVCI）** 与 **Hyper-V / VBS**，开启测试签名模式：
  ```cmd
  bcdedit /set testsigning on
  bcdedit /set hypervisorlaunchtype off
  ```

## 快速上手

1. **导入签名证书并加载驱动**（管理员 CMD）：
   ```cmd
   certutil -addstore Root C:\test\<你的测试证书>.cer
   certutil -addstore TrustedPublisher C:\test\<你的测试证书>.cer

   sc create MyHV type= kernel binPath= C:\test\MyHypervisorDriver.sys
   sc start MyHV
   ```
2. **查询目标设备十六进制 BDF**（PowerShell，勿直接使用设备管理器十进制位置）：
   ```powershell
   Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\*' | ForEach-Object {
     $bus = (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName 'DEVPKEY_Device_BusNumber' -ErrorAction SilentlyContinue).Data
     $addr = (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName 'DEVPKEY_Device_Address' -ErrorAction SilentlyContinue).Data
     if ($null -ne $bus -and $null -ne $addr) {
       "{0:X2}:{1:X2}.{2:X}  |  {3}" -f $bus, (($addr -shr 16) -band 0x1F), ($addr -band 0x7), $_.FriendlyName
     }
   } | Sort-Object
   ```
3. **运行 `VtdTool.exe`**（管理员身份），按菜单完成测试：
   * `[8]` 回滚清理 → `[3]` 分配测试页 → `[1]` 切换为目标不可信 BDF（如 `08:00.0`）→ `[4]` 回车封锁该页 → 发起 DMA 读/写 → `[6]` 查看拦截故障 → `[5]` 校验测试页完好 → `[8]` 回滚放行。
   * **注意**：避开 NVMe、SATA、VMD、USB、ME 控制器及当前远程网卡；`[1]` 仅修改本地 BDF，`[4]` 才会下发封锁。
4. **卸载驱动**：
   ```cmd
   sc stop MyHV
   sc delete MyHV
   ```

## 当前限制

* **单受限域模式（`DID=1`）**：当前所有被接管的设备共用一张 SLPT（黑名单封锁），受信任设备需留在默认直通域（`DID=0`）；多域白名单隔离待后续扩展。
* **硬件模式范围**：仅放行 Legacy 模式（`TTM=0`）、4 级页表、2MB/1GB 大页及 128-bit QI 描述符；Scalable Mode（`TTM=1`）或 256-bit QI 平台会被安全门禁拒绝接管。
* **单槽位轮询**：实测平台多为 `NFR=1`（仅保留首条故障记录），读写测试需分开触发并在每次触发后立即按 `[6]` 读取清零。

## 免责声明

本工具及文档按“现状（AS IS）”提供，不附带任何明示或默示担保。严禁用于未授权的物理内存访问、绕过安全机制或其他违法用途；使用前请备份数据与恢复密钥，因使用或误用本工具导致的任何系统崩溃、数据丢失、硬件损坏或法律责任由使用者自行承担。第三方项目（如 `Hypervisor From Scratch`、`PCILeech`）版权归原作者所有。
