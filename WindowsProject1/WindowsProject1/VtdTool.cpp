#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

#define IOCTL_VTD_ATTACH_BDF       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x901, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VTD_PROTECT_PA       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x902, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VTD_DUMP_FAULTS      CTL_CODE(FILE_DEVICE_UNKNOWN, 0x903, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VTD_RESTORE          CTL_CODE(FILE_DEVICE_UNKNOWN, 0x904, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VTD_ALLOC_TEST_PAGE  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x905, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VTD_CHECK_TEST_PAGE  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x906, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define VTD_MAX_FAULT_RECORDS 16
#define VTD_MAX_PHYS_ADDR (1ULL << 39) // 本机 MGAW = 39-bit (512GB)

struct VTD_BDF_REQUEST {
    UINT8 Bus;
    UINT8 Dev;
    UINT8 Func;
    UINT8 Reserved;
};

struct VTD_PROTECT_REQUEST {
    UINT8  Bus;
    UINT8  Dev;
    UINT8  Func;
    UINT8  Reserved;
    UINT64 PhysicalAddress;
};

#pragma pack(push, 1)
struct VTD_FAULT_RECORD {
    UINT64 Address;    // 发生越权 DMA 的 4KB 对齐物理地址
    UINT16 SourceId;   // Requester ID (BDF)
    UINT8  Bus;
    UINT8  Dev;
    UINT8  Func;
    UINT8  IsRead;     // 1 = 读(Read), 0 = 写(Write)
    UINT8  Reason;     // FR 故障原因码
    UINT8  SlotIndex;  // 硬件 FRCD 槽位号
};

struct VTD_FAULT_REPORT {
    UINT8            Initialized;   // 1 = 引擎已初始化, 0 = 尚未初始化
    UINT8            Reserved1[3];
    UINT32           Fsts;          // 读取时的 FSTS 原值 (清除 PFO 前)
    UINT32           Nfr;           // 硬件 FRCD 槽位总数
    UINT32           TotalFaults;   // 本次检测并清除的故障总数
    UINT32           ReturnedCount; // Records[] 实际填入条数 (<= VTD_MAX_FAULT_RECORDS)
    UINT32           Reserved2;
    VTD_FAULT_RECORD Records[VTD_MAX_FAULT_RECORDS];
};

struct VTD_TEST_PAGE_REPORT {
    UINT8  Allocated;        // 1 = 已分配测试页, 0 = 尚未分配
    UINT8  HeaderOk;         // 1 = 头部魔数完好, 0 = 被篡改
    UINT8  BodyOk;           // 1 = 填充区完好, 0 = 被篡改
    UINT8  Reserved1[5];
    UINT64 PhysicalAddress;  // 测试页物理地址 (PA)
    UINT32 FirstBadOffset;   // 填充区首个异常偏移 (BodyOk=1 时为 0)
    UINT32 Reserved2;
    UINT64 FirstBadValue;    // 填充区首个异常 8 字节值 (预期 0x1122334455667788)
    UINT8  FirstBytes[16];   // 页首前 16 字节快照
    UINT8  CanaryText[24];   // 页首字符串快照
};
#pragma pack(pop)

static UINT8  g_TargetBus = 0x00;
static UINT8  g_TargetDev = 0x1F;
static UINT8  g_TargetFunc = 0x03;

static bool   g_HasTestPa = false;
static UINT64 g_LastTestPa = 0;

static void TrimLine(char* s)
{
    if (!s) return;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n' ||
        s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
    char* start = s;
    while (*start == ' ' || *start == '\t') start++;
    if (start != s) {
        memmove(s, start, strlen(start) + 1);
    }
}

static bool ReadLine(const char* prompt, char* buf, size_t bufSize)
{
    printf("%s", prompt);
    fflush(stdout);
    if (!fgets(buf, (int)bufSize, stdin)) {
        return false;
    }
    if (strchr(buf, '\n') == NULL) {
        int ch;
        while ((ch = getchar()) != '\n' && ch != EOF) {}
    }
    TrimLine(buf);
    return true;
}

static void PauseForMenu(void)
{
    char tmp[16];
    ReadLine("\n按回车键返回主菜单...", tmp, sizeof(tmp));
}

static bool ParseHexU64(const char* s, UINT64* outVal)
{
    if (!s || !*s) return false;
    const char* p = s;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }
    if (!*p) return false;
    for (const char* q = p; *q; q++) {
        if (!isxdigit((unsigned char)*q)) return false;
    }
    errno = 0;
    char* end = NULL;
    unsigned long long val = _strtoui64(p, &end, 16);
    if (errno != 0 || end == p || *end != '\0') return false;
    *outVal = (UINT64)val;
    return true;
}

static bool ParseBdf(const char* s, UINT8* outBus, UINT8* outDev, UINT8* outFunc)
{
    char tmp[64];
    if (!s) return false;
    size_t len = strlen(s);
    if (len == 0 || len >= sizeof(tmp)) return false;

    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == ':' || c == '.' || c == ',') c = ' ';
        tmp[i] = c;
    }
    tmp[len] = '\0';

    unsigned int b = 0, d = 0, f = 0;
    char extra = 0;
    if (sscanf_s(tmp, "%x %x %x %c", &b, &d, &f, &extra, 1) != 3) {
        return false;
    }
    if (b > 0xFF || d >= 32 || f >= 8) {
        return false;
    }
    *outBus = (UINT8)b;
    *outDev = (UINT8)d;
    *outFunc = (UINT8)f;
    return true;
}

static const char* GetKnownDeviceName(UINT8 bus, UINT8 dev, UINT8 func)
{
    if (bus == 0x00 && dev == 0x1F && func == 0x03) return "HD Audio 控制器 (推荐首测)";
    if (bus == 0x01 && dev == 0x00 && func == 0x00) return "3D 视频控制器 (独立总线)";
    if (bus == 0x03 && dev == 0x00 && func == 0x00) return "MediaTek Wi-Fi 6 MT7921";
    if (bus == 0x00 && dev == 0x02 && func == 0x00) return "Intel UHD 620 [属 DRHD#1]";
    if (bus == 0x02 && dev == 0x00 && func == 0x00) return "NVMe 系统盘 [谨慎]";
    if (bus == 0x00 && dev == 0x14 && func == 0x00) return "USB 3.0 控制器 [谨慎]";
    if (bus == 0x00 && dev == 0x17 && func == 0x00) return "SATA 控制器 [谨慎]";
    return "自定义设备";
}

static bool IsRiskyDevice(UINT8 bus, UINT8 dev, UINT8 func)
{
    return (bus == 0x00 && dev == 0x02 && func == 0x00) ||
        (bus == 0x02 && dev == 0x00 && func == 0x00) ||
        (bus == 0x00 && dev == 0x14 && func == 0x00) ||
        (bus == 0x00 && dev == 0x17 && func == 0x00);
}

static bool ConfirmRiskyDeviceIfNeeded(void)
{
    if (!IsRiskyDevice(g_TargetBus, g_TargetDev, g_TargetFunc)) {
        return true;
    }
    char ans[16];
    printf("\n[提示] 当前目标 %02X:%02X.%X (%s) 为系统关键设备或不在 DRHD#2 范围。\n",
        g_TargetBus, g_TargetDev, g_TargetFunc,
        GetKnownDeviceName(g_TargetBus, g_TargetDev, g_TargetFunc));
    if (!ReadLine("确认仍要继续? (输入 y 确认，其他取消): ", ans, sizeof(ans))) {
        return false;
    }
    return (_stricmp(ans, "y") == 0);
}

static const char* GetFaultReasonText(UINT8 reason)
{
    switch (reason) {
    case 0x01: return "根表项 Present=0";
    case 0x02: return "上下文表项 Present=0";
    case 0x03: return "上下文表项配置无效";
    case 0x04: return "访问地址超出 MGAW";
    case 0x05: return "DMA 写权限被拦截";
    case 0x06: return "DMA 读权限被拦截";
    case 0x07: return "页表项保留位非零";
    default:   return "其他 VT-d 故障 (可对照 Intel VT-d 手册 Fault Reasons 表)";
    }
}

static HANDLE OpenVtdDevice(void)
{
    HANDLE h = CreateFileA("\\\\.\\MyVtdDevice",
        GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        printf("[失败] 无法打开 \\\\.\\MyVtdDevice (LastError=%lu)\n", err);
        if (err == ERROR_FILE_NOT_FOUND) {
            printf("       提示: 驱动未启动 (sc start MyHV)，或加载的仍是旧版 .sys。\n");
        }
        else if (err == ERROR_ACCESS_DENIED) {
            printf("       提示: 权限不足，请右键“以管理员身份运行” VtdTool.exe。\n");
        }
    }
    return h;
}

static void PrintIoctlFailure(const char* action, DWORD err)
{
    printf("[失败] %s 失败 (LastError=%lu)\n", action, err);
    if (err == ERROR_INVALID_FUNCTION) {
        printf("       提示: 当前驱动不支持此控制码；请确认测试机已替换为最新编译的 .sys。\n");
    }
    else if (err == ERROR_INVALID_PARAMETER) {
        printf("       提示: 参数无效（请检查 BDF 是否合法，物理地址是否小于 0x8000000000）。\n");
    }
    else {
        printf("       提示: 请查看 DebugView 中 [VT-d] 日志获取详细原因。\n");
    }
}

static void DoSelectDevice(void)
{
    char buf[64];
    printf("\n--- 切换目标设备 (输入十六进制 BDF) ---\n");
    printf("  [1] 00:1F.3  HD Audio 控制器 (推荐首测)\n");
    printf("  [2] 01:00.0  3D 视频控制器 (独立总线)\n");
    printf("  [3] 03:00.0  Wi-Fi 6 MT7921 (仅建议本地操作时选)\n");
    printf("  [4] 自定义输入 (支持 00:1F.3 或 00 1F 3)\n");
    printf("  [0] 取消\n");

    if (!ReadLine("请选择: ", buf, sizeof(buf))) return;

    if (strcmp(buf, "1") == 0) {
        g_TargetBus = 0x00; g_TargetDev = 0x1F; g_TargetFunc = 0x03;
    }
    else if (strcmp(buf, "2") == 0) {
        g_TargetBus = 0x01; g_TargetDev = 0x00; g_TargetFunc = 0x00;
    }
    else if (strcmp(buf, "3") == 0) {
        g_TargetBus = 0x03; g_TargetDev = 0x00; g_TargetFunc = 0x00;
    }
    else if (strcmp(buf, "4") == 0) {
        if (!ReadLine("请输入十六进制 BDF (如 00:1F.3): ", buf, sizeof(buf))) return;
        UINT8 b = 0, d = 0, f = 0;
        if (!ParseBdf(buf, &b, &d, &f)) {
            printf("[失败] BDF 格式错误（Bus: 00-FF, Dev: 00-1F, Func: 0-7）。\n");
            return;
        }
        g_TargetBus = b; g_TargetDev = d; g_TargetFunc = f;
    }
    else {
        return;
    }

    printf("[已切换] 当前目标设备: %02X:%02X.%X (%s)\n",
        g_TargetBus, g_TargetDev, g_TargetFunc,
        GetKnownDeviceName(g_TargetBus, g_TargetDev, g_TargetFunc));
}

static bool RunAttach(void)
{
    if (!ConfirmRiskyDeviceIfNeeded()) return false;
    HANDLE h = OpenVtdDevice();
    if (h == INVALID_HANDLE_VALUE) return false;

    VTD_BDF_REQUEST req = { g_TargetBus, g_TargetDev, g_TargetFunc, 0 };
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_VTD_ATTACH_BDF, &req, sizeof(req), NULL, 0, &ret, NULL);
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);

    if (ok) {
        printf("[成功] 已挂载 %02X:%02X.%X 到 1:1 恒等映射 SLPT。\n",
            g_TargetBus, g_TargetDev, g_TargetFunc);
    }
    else {
        PrintIoctlFailure("挂载设备(attach)", err);
    }
    return ok != FALSE;
}

static bool RunTestAlloc(void)
{
    HANDLE h = OpenVtdDevice();
    if (h == INVALID_HANDLE_VALUE) return false;

    UINT64 pa = 0;
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_VTD_ALLOC_TEST_PAGE, NULL, 0, &pa, sizeof(pa), &ret, NULL);
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);

    if (ok && ret >= sizeof(pa)) {
        g_HasTestPa = true;
        g_LastTestPa = pa;
        printf("[成功] 4KB 特征测试物理页已分配/重置:\n");
        printf("       物理地址 (PA) : 0x%llX\n", pa);
        printf("       页帧号  (PFN) : 0x%llX\n", pa >> 12);
        printf("       PCILeech 参考 : pcileech.exe display -min 0x%llX -max 0x%llX\n", pa, pa + 0x100);
        return true;
    }

    PrintIoctlFailure("分配测试页(testalloc)", ok ? ERROR_INVALID_DATA : err);
    return false;
}

static bool RunProtectPa(UINT64 physAddr)
{
    if (physAddr >= VTD_MAX_PHYS_ADDR) {
        printf("[失败] 地址 0x%llX 超出本机 39-bit 物理地址范围 (0x0 - 0x7FFFFFFFFF)。\n", physAddr);
        printf("       提示: 请确认输入的是物理地址(PA)，不是 0xFFFF... 虚拟地址(VA)。\n");
        return false;
    }
    if (!ConfirmRiskyDeviceIfNeeded()) return false;

    UINT64 aligned = physAddr & ~0xFFFULL;
    if (aligned != physAddr) {
        printf("[提示] 保护粒度为 4KB，已自动从 0x%llX 向下对齐至页首 0x%llX。\n", physAddr, aligned);
    }

    HANDLE h = OpenVtdDevice();
    if (h == INVALID_HANDLE_VALUE) return false;

    VTD_PROTECT_REQUEST req = { g_TargetBus, g_TargetDev, g_TargetFunc, 0, aligned };
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_VTD_PROTECT_PA, &req, sizeof(req), NULL, 0, &ret, NULL);
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);

    if (ok) {
        printf("[成功] 已封锁 %02X:%02X.%X 对物理页 0x%llX 的 DMA 读写。\n",
            g_TargetBus, g_TargetDev, g_TargetFunc, aligned);
    }
    else {
        PrintIoctlFailure("封锁物理页(protect)", err);
    }
    return ok != FALSE;
}

static void DoProtectInteractive(void)
{
    char buf[64];
    printf("\n--- 封锁物理页 DMA 读写 (目标设备: %02X:%02X.%X) ---\n",
        g_TargetBus, g_TargetDev, g_TargetFunc);

    if (g_HasTestPa) {
        printf("请输入十六进制物理地址 (直接回车使用最近测试页 0x%llX): ", g_LastTestPa);
    }
    else {
        printf("请输入十六进制物理地址 (带或不带 0x 均可): ");
    }
    fflush(stdout);

    if (!ReadLine("", buf, sizeof(buf))) return;

    UINT64 pa = 0;
    if (buf[0] == '\0') {
        if (!g_HasTestPa) {
            printf("[取消] 尚未分配测试物理页，请先执行选项 [3] 或手动输入地址。\n");
            return;
        }
        pa = g_LastTestPa;
    }
    else if (!ParseHexU64(buf, &pa)) {
        printf("[失败] 十六进制地址格式无效。\n");
        return;
    }

    RunProtectPa(pa);
}

static bool RunTestCheck(void)
{
    HANDLE h = OpenVtdDevice();
    if (h == INVALID_HANDLE_VALUE) return false;

    VTD_TEST_PAGE_REPORT report = { 0 };
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_VTD_CHECK_TEST_PAGE,
        NULL, 0, &report, sizeof(report), &ret, NULL);
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);

    if (!ok) {
        if (err == ERROR_INSUFFICIENT_BUFFER) {
            printf("[失败] 测试页校验缓冲区大小不匹配，请确认驱动与 VtdTool.exe 已同步更新。\n");
        }
        else {
            PrintIoctlFailure("校验测试页(testcheck)", err);
        }
        return false;
    }
    if (ret < sizeof(report)) {
        printf("[失败] 驱动未返回完整校验结构体 (ret=%lu, 预期=%zu)，请确认已替换新版 .sys。\n",
            ret, sizeof(report));
        return false;
    }

    if (!report.Allocated) {
        printf("[提示] 尚未分配测试物理页，请先执行选项 [3] (testalloc)。\n");
        return false;
    }

    char preview[sizeof(report.CanaryText)];
    size_t textLen = sizeof(report.CanaryText) - 1;
    for (size_t i = 0; i < textLen; i++) {
        unsigned char c = report.CanaryText[i];
        if (c == '\0') {
            preview[i] = '\0';
            break;
        }
        preview[i] = (c >= 0x20 && c <= 0x7E) ? (char)c : '.';
    }
    preview[textLen] = '\0';

    printf("\n--- 测试物理页校验结果 ---\n");
    printf("  物理地址 (PA)  : 0x%llX\n", report.PhysicalAddress);
    printf("  头部魔数校验   : %s\n", report.HeaderOk ? "完好" : "被篡改!");
    printf("  填充区校验     : %s\n", report.BodyOk ? "完好" : "被篡改!");
    if (!report.BodyOk) {
        printf("  首个异常偏移   : +0x%X\n", report.FirstBadOffset);
        printf("  实际值/预期值  : 0x%016llX / 0x1122334455667788\n", report.FirstBadValue);
    }
    printf("  页首前 16 字节 : ");
    for (size_t i = 0; i < sizeof(report.FirstBytes); i++) {
        printf("%02X%s", report.FirstBytes[i], (i + 1 < sizeof(report.FirstBytes)) ? " " : "\n");
    }
    printf("  页首文本快照   : \"%s\"\n", preview);
    return (report.HeaderOk && report.BodyOk);
}

static bool RunDumpFaults(void)
{
    HANDLE h = OpenVtdDevice();
    if (h == INVALID_HANDLE_VALUE) return false;

    VTD_FAULT_REPORT report = { 0 };
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_VTD_DUMP_FAULTS,
        NULL, 0, &report, sizeof(report), &ret, NULL);
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);

    if (!ok) {
        if (err == ERROR_INSUFFICIENT_BUFFER) {
            printf("[失败] 故障报告缓冲区大小不匹配，请确认驱动与 VtdTool.exe 已同步更新。\n");
        }
        else {
            PrintIoctlFailure("读取故障记录(faults)", err);
        }
        return false;
    }
    if (ret < sizeof(report)) {
        printf("[失败] 驱动未返回完整故障结构体 (ret=%lu, 预期=%zu)，请确认已替换新版 .sys。\n",
            ret, sizeof(report));
        return false;
    }

    if (!report.Initialized) {
        printf("[提示] VT-d 引擎尚未初始化，无故障记录（请先执行选项 [2] 或 [4]）。\n");
        return true;
    }

    UINT32 ppf = (report.Fsts >> 1) & 1U;
    UINT32 pfo = report.Fsts & 1U;
    UINT32 iqe = (report.Fsts >> 4) & 1U;
    UINT32 ice = (report.Fsts >> 5) & 1U;
    UINT32 ite = (report.Fsts >> 6) & 1U;

    printf("\n--- VT-d 故障寄存器状态 (已读取并清除) ---\n");
    printf("  FSTS 寄存器    : 0x%X (PPF=%u PFO=%u IQE=%u ICE=%u ITE=%u)\n",
        report.Fsts, ppf, pfo, iqe, ice, ite);
    printf("  FRCD 槽位数    : %u (NFR)\n", report.Nfr);
    printf("  捕获故障条数   : %u\n", report.TotalFaults);

    if (report.TotalFaults == 0) {
        printf("  结论           : 暂无被拦截的 DMA 故障记录。\n");
    }
    else {
        for (UINT32 i = 0; i < report.ReturnedCount; i++) {
            const VTD_FAULT_RECORD* rec = &report.Records[i];
            printf("  [%u] 槽位=%u | 源设备=%02X:%02X.%X (SID=0x%04X) | 类型=%s | 原因=0x%02X (%s) | 物理地址=0x%llX\n",
                i + 1,
                rec->SlotIndex,
                rec->Bus, rec->Dev, rec->Func,
                rec->SourceId,
                rec->IsRead ? "读(Read)" : "写(Write)",
                rec->Reason,
                GetFaultReasonText(rec->Reason),
                rec->Address);
        }
        if (report.TotalFaults > report.ReturnedCount) {
            printf("  [提示] 另有 %u 条故障超出缓冲区上限 (%d)，硬件槽位均已一并清除。\n",
                report.TotalFaults - report.ReturnedCount, VTD_MAX_FAULT_RECORDS);
        }
    }

    if (pfo) {
        printf("  [提示] PFO=1 表示故障槽位曾发生溢出（本机 NFR=%u 仅保留清除前首条），本次已清零。\n",
            report.Nfr);
    }
    return true;
}

static void RunRestore(void)
{
    HANDLE h = OpenVtdDevice();
    if (h == INVALID_HANDLE_VALUE) return;

    DWORD ret = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_VTD_RESTORE, NULL, 0, NULL, 0, &ret, NULL);
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);

    if (ok) {
        printf("[成功] 已回滚原始根表并释放自建页表。\n");
    }
    else {
        PrintIoctlFailure("回滚根表(restore)", err);
    }
}

static void DoSafeSelfTest(void)
{
    printf("\n--- 一键无伤拆页自检 (%02X:%02X.%X) ---\n",
        g_TargetBus, g_TargetDev, g_TargetFunc);
    if (!ConfirmRiskyDeviceIfNeeded()) return;

    if (!RunTestAlloc()) return;
    if (!RunProtectPa(g_LastTestPa)) return;
    RunDumpFaults();
    RunTestCheck();
    printf("\n[完成] 预期上方输出: FSTS=0x0 / 捕获故障条数=0 / 头部=完好 / 填充区=完好。\n");
}

static void DoAddressHelper(void)
{
    char mode[16], addrBuf[64];
    printf("\n--- 地址换算小工具 (核对 PCILeech / PFN / 4KB 页首) ---\n");
    printf("  [1] 输入的是字节物理地址 (PA)\n");
    printf("  [2] 输入的是页帧号 (PFN，自动左移 12 位)\n");
    if (!ReadLine("请选择: ", mode, sizeof(mode))) return;
    if (strcmp(mode, "1") != 0 && strcmp(mode, "2") != 0) return;

    if (!ReadLine("请输入十六进制数值 (带或不带 0x): ", addrBuf, sizeof(addrBuf))) return;
    UINT64 v = 0;
    if (!ParseHexU64(addrBuf, &v)) {
        printf("[失败] 数值格式无效。\n");
        return;
    }

    UINT64 pa = (strcmp(mode, "2") == 0) ? (v << 12) : v;
    UINT64 pageBase = pa & ~0xFFFULL;
    printf("\n  字节物理地址 (PA) : 0x%llX\n", pa);
    printf("  4KB 页首 (protect): 0x%llX\n", pageBase);
    printf("  页帧号 (PFN)      : 0x%llX\n", pageBase >> 12);
    printf("  39-bit 范围检查   : %s\n", (pa < VTD_MAX_PHYS_ADDR) ? "合法" : "超出范围 (可能是虚拟地址 VA)");
    if (pa < VTD_MAX_PHYS_ADDR) {
        printf("  PCILeech 读取参考 : pcileech.exe display -min 0x%llX -max 0x%llX\n",
            pageBase, pageBase + 0x100);
    }
}

static void PrintMenu(void)
{
    printf("\n====================================================\n");
    printf("         VT-d 内存保护与隔离 交互测试工具\n");
    printf("----------------------------------------------------\n");
    printf("  当前目标设备 (BDF) : %02X:%02X.%X (%s)\n",
        g_TargetBus, g_TargetDev, g_TargetFunc,
        GetKnownDeviceName(g_TargetBus, g_TargetDev, g_TargetFunc));
    if (g_HasTestPa) {
        printf("  最近测试物理页 (PA): 0x%llX\n", g_LastTestPa);
    }
    else {
        printf("  最近测试物理页 (PA): 尚未分配\n");
    }
    printf("----------------------------------------------------\n");
    printf("  [1] 切换目标设备 (预设 00:1F.3 / 01:00.0 / 自定义)\n");
    printf("  [2] 挂载目标设备至 1:1 SLPT (attach)\n");
    printf("  [3] 分配/重置 4KB 特征测试页 (testalloc)\n");
    printf("  [4] 封锁物理页的 DMA 读写权限 (protect)\n");
    printf("  [5] 校验特征测试页是否被篡改 (testcheck)\n");
    printf("  [6] 读取并清除 DMA 拦截故障记录 (faults)\n");
    printf("  [7] 一键无伤拆页自检 (alloc -> protect -> faults -> check)\n");
    printf("  [8] 回滚系统原始根表并释放页表 (restore)\n");
    printf("  [9] 地址换算工具 (PA / PFN / 4KB 页首 / PCILeech 参考)\n");
    printf("  [0] 退出\n");
    printf("====================================================\n");
}

int main(void)
{
    char choice[32];
    for (;;) {
        PrintMenu();
        if (!ReadLine("请输入选项编号: ", choice, sizeof(choice))) {
            break;
        }

        if (strcmp(choice, "0") == 0) {
            break;
        }
        else if (strcmp(choice, "1") == 0) {
            DoSelectDevice();
        }
        else if (strcmp(choice, "2") == 0) {
            RunAttach();
        }
        else if (strcmp(choice, "3") == 0) {
            RunTestAlloc();
        }
        else if (strcmp(choice, "4") == 0) {
            DoProtectInteractive();
        }
        else if (strcmp(choice, "5") == 0) {
            RunTestCheck();
        }
        else if (strcmp(choice, "6") == 0) {
            RunDumpFaults();
        }
        else if (strcmp(choice, "7") == 0) {
            DoSafeSelfTest();
        }
        else if (strcmp(choice, "8") == 0) {
            RunRestore();
        }
        else if (strcmp(choice, "9") == 0) {
            DoAddressHelper();
        }
        else {
            printf("[提示] 无效选项，请输入 0 到 9 之间的数字。\n");
        }

        PauseForMenu();
    }
    return 0;
}
