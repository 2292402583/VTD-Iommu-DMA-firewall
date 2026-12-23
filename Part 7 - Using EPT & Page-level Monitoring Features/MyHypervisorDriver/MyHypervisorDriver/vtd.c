#include "vtd.h"
#include <intrin.h>

#define SystemFirmwareTableInformation 76
#define ACPI_PROVIDER_SIGNATURE 0x41435049 // 'ACPI'
#define DMAR_TABLE_SIGNATURE    0x52414D44 // 'DMAR'

// VT-d 寄存器偏移
#define VTD_REG_VER    0x00
#define VTD_REG_CAP    0x08
#define VTD_REG_ECAP   0x10
#define VTD_REG_GCMD   0x18
#define VTD_REG_GSTS   0x1C
#define VTD_REG_RTADDR 0x20
#define VTD_REG_FSTS   0x34
#define VTD_REG_FECTL  0x38
#define VTD_REG_IQH    0x80
#define VTD_REG_IQT    0x88
#define VTD_REG_IQA    0x90

// GSTS / GCMD 关键位
#define VTD_GCMD_TE    (1U << 31)
#define VTD_GCMD_SRTP  (1U << 30)
#define VTD_GCMD_QIE   (1U << 26)
#define VTD_GCMD_IRE   (1U << 25)
#define VTD_GCMD_CFI   (1U << 23)
#define VTD_GCMD_PRESERVE_MASK (VTD_GCMD_TE | VTD_GCMD_QIE | VTD_GCMD_IRE | VTD_GCMD_CFI)
#define VTD_GSTS_RTPS  (1U << 30)
#define VTD_GSTS_TES   (1U << 31)
#define VTD_GSTS_QIES  (1U << 26)

// FSTS 队列错误位 (IQE | ICE | ITE)
#define VTD_FSTS_QI_ERR_MASK 0x70U

// FECTL 故障事件控制位 (IM=1: 屏蔽向 OS 发故障中断，但仍阻断 DMA 并写入 FRCD)
#define VTD_FECTL_IM   (1U << 31)

// SLPT 页表位
#define VTD_PTE_R      (1ULL << 0)
#define VTD_PTE_W      (1ULL << 1)
#define VTD_PTE_RW     (VTD_PTE_R | VTD_PTE_W)
#define VTD_PTE_SP     (1ULL << 7) // Super Page (1GB PDPTE / 2MB PDE)

#define VTD_PROTECT_DID 1U
#define VTD_MAX_TRACKED_PAGES 256
#define VTD_MAX_PHYS_ADDR (1ULL << 39) // 本机 MGAW = 39-bit (512GB)

NTSYSAPI NTSTATUS NTAPI ZwQuerySystemInformation(
    ULONG SystemInformationClass,
    PVOID SystemInformation,
    ULONG SystemInformationLength,
    PULONG ReturnLength
);

#pragma pack(push, 1)
typedef struct _ACPI_DMAR_HEADER {
    UINT32 Signature;
    UINT32 Length;
    UINT8  Revision;
    UINT8  Checksum;
    UINT8  OemId[6];
    UINT64 OemTableId;
    UINT32 OemRevision;
    UINT32 CreatorId;
    UINT32 CreatorRevision;
    UINT8  HostAddressWidth;
    UINT8  Flags;
    UINT8  Reserved[10];
} ACPI_DMAR_HEADER, *PACPI_DMAR_HEADER;

typedef struct _DMAR_STRUCTURE_HEADER {
    UINT16 Type;
    UINT16 Length;
} DMAR_STRUCTURE_HEADER, *PDMAR_STRUCTURE_HEADER;

typedef struct _DMAR_DRHD {
    DMAR_STRUCTURE_HEADER Header;
    UINT8  Flags;
    UINT8  Reserved;
    UINT16 SegmentNumber;
    UINT64 RegisterBaseAddress;
} DMAR_DRHD, *PDMAR_DRHD;

typedef struct _VTD_ROOT_ENTRY {
    UINT64 Lo;
    UINT64 Hi;
} VTD_ROOT_ENTRY, *PVTD_ROOT_ENTRY;

typedef struct _VTD_CONTEXT_ENTRY {
    UINT64 Lo;
    UINT64 Hi;
} VTD_CONTEXT_ENTRY, *PVTD_CONTEXT_ENTRY;

typedef struct _VTD_QI_DESC {
    UINT64 Lo;
    UINT64 Hi;
} VTD_QI_DESC, *PVTD_QI_DESC;
#pragma pack(pop)

typedef struct _VTD_TRACKED_PAGE {
    PVOID  Va;
    UINT64 Pa;
} VTD_TRACKED_PAGE;

typedef struct _VTD_STATE {
    BOOLEAN Initialized;
    BOOLEAN TableSwitched;
    UINT64  DrhdBase;
    PUCHAR  Regs;

    UINT64  Cap;
    UINT64  Ecap;
    UINT32  Fro;
    UINT32  Nfr;
    BOOLEAN PsiSupported;

    UINT64  OriginalRtAddr;
    UINT64  IqPhysBase;
    SIZE_T  IqBytes;
    PUCHAR  IqVa;
    BOOLEAN IqNeedsUnmap;

    PVOID   QiStatusVa;
    UINT64  QiStatusPa;
    UINT32  QiSeq;

    PVTD_ROOT_ENTRY    NewRootVa;
    UINT64             NewRootPa;
    PVTD_CONTEXT_ENTRY BusCtxVa[256];

    PUINT64 SlptPml4Va;
    UINT64  SlptPml4Pa;
    PUINT64 SlptPdptVa;
    UINT64  SlptPdptPa;

    VTD_TRACKED_PAGE AllocPages[VTD_MAX_TRACKED_PAGES];
    UINT32           AllocCount;

    UINT32  OriginalFectl;
    BOOLEAN FectlMasked;
} VTD_STATE;

static VTD_STATE g_Vtd = { 0 };

static PVOID      g_TestPageVa = NULL;
static UINT64     g_TestPagePa = 0;
static const char g_TestCanary[] = "VTD_CANARY_TEST_2026!";

// 针对 C=0 的硬件单元，修改任意页表或描述符后必须刷 CPU 缓存
static VOID FlushCacheRange(PVOID va, SIZE_T size)
{
    PUCHAR ptr = (PUCHAR)((ULONG_PTR)va & ~63ULL);
    PUCHAR end = (PUCHAR)va + size;
    for (; ptr < end; ptr += 64) {
        _mm_clflush(ptr);
    }
    _mm_mfence();
}

static NTSTATUS ReadPhysicalPageSafe(UINT64 physAddr, PVOID buffer, SIZE_T size)
{
    MM_COPY_ADDRESS src;
    SIZE_T bytesCopied = 0;
    NTSTATUS status;

    src.PhysicalAddress.QuadPart = (LONGLONG)physAddr;
    status = MmCopyMemory(buffer, src, size, MM_COPY_MEMORY_PHYSICAL, &bytesCopied);
    if (NT_SUCCESS(status) && bytesCopied == size) {
        return STATUS_SUCCESS;
    }

    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)physAddr;
    PVOID mapped = MmMapIoSpace(pa, size, MmCached);
    if (mapped) {
        RtlCopyMemory(buffer, mapped, size);
        MmUnmapIoSpace(mapped, size);
        return STATUS_SUCCESS;
    }

    return status;
}

static PVOID AllocTrackedPage(UINT64* outPa)
{
    if (g_Vtd.AllocCount >= VTD_MAX_TRACKED_PAGES) {
        DbgPrint("[VT-d] 跟踪页表池已满 (%u)\n", VTD_MAX_TRACKED_PAGES);
        return NULL;
    }

    PHYSICAL_ADDRESS maxPa;
    maxPa.QuadPart = (LONGLONG)(VTD_MAX_PHYS_ADDR - 1);

    PVOID va = MmAllocateContiguousMemory(PAGE_SIZE, maxPa);
    if (!va) {
        return NULL;
    }

    RtlZeroMemory(va, PAGE_SIZE);
    UINT64 pa = (UINT64)MmGetPhysicalAddress(va).QuadPart;
    g_Vtd.AllocPages[g_Vtd.AllocCount].Va = va;
    g_Vtd.AllocPages[g_Vtd.AllocCount].Pa = pa;
    g_Vtd.AllocCount++;

    if (outPa) *outPa = pa;
    return va;
}

static PVOID FindTrackedVirtByPa(UINT64 pa)
{
    UINT64 aligned = pa & ~0xFFFULL;
    for (UINT32 i = 0; i < g_Vtd.AllocCount; i++) {
        if (g_Vtd.AllocPages[i].Pa == aligned) {
            return g_Vtd.AllocPages[i].Va;
        }
    }
    return NULL;
}

// 寻找包含 INCLUDE_PCI_ALL (Flags & 1) 的 DRHD 基地址
static NTSTATUS FindPrimaryDrhdBase(UINT64* outBase)
{
    SYSTEM_FIRMWARE_TABLE_INFORMATION query = { 0 };
    ULONG requiredSize = 0;
    NTSTATUS status;

    query.ProviderSignature = ACPI_PROVIDER_SIGNATURE;
    query.Action = SystemFirmwareTable_Get;
    query.TableID = DMAR_TABLE_SIGNATURE;

    status = ZwQuerySystemInformation(SystemFirmwareTableInformation, &query, sizeof(query), &requiredSize);
    if (status != STATUS_BUFFER_TOO_SMALL || requiredSize < sizeof(SYSTEM_FIRMWARE_TABLE_INFORMATION)) {
        return STATUS_NOT_FOUND;
    }

    PSYSTEM_FIRMWARE_TABLE_INFORMATION info = (PSYSTEM_FIRMWARE_TABLE_INFORMATION)ExAllocatePoolWithTag(NonPagedPool, requiredSize, 'dtvM');
    if (!info) return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(info, requiredSize);
    info->ProviderSignature = ACPI_PROVIDER_SIGNATURE;
    info->Action = SystemFirmwareTable_Get;
    info->TableID = DMAR_TABLE_SIGNATURE;
    info->TableBufferLength = requiredSize - FIELD_OFFSET(SYSTEM_FIRMWARE_TABLE_INFORMATION, TableBuffer);

    status = ZwQuerySystemInformation(SystemFirmwareTableInformation, info, requiredSize, &requiredSize);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(info, 'dtvM');
        return status;
    }

    PACPI_DMAR_HEADER dmar = (PACPI_DMAR_HEADER)info->TableBuffer;
    UINT32 offset = sizeof(ACPI_DMAR_HEADER);
    BOOLEAN found = FALSE;

    while (offset + sizeof(DMAR_STRUCTURE_HEADER) <= dmar->Length) {
        PDMAR_STRUCTURE_HEADER hdr = (PDMAR_STRUCTURE_HEADER)((PUCHAR)dmar + offset);
        if (hdr->Length < sizeof(DMAR_STRUCTURE_HEADER) || offset + hdr->Length > dmar->Length) break;

        if (hdr->Type == 0) {
            PDMAR_DRHD drhd = (PDMAR_DRHD)hdr;
            if (drhd->Flags & 1) { // INCLUDE_PCI_ALL
                *outBase = drhd->RegisterBaseAddress;
                found = TRUE;
                break;
            }
        }
        offset += hdr->Length;
    }

    ExFreePoolWithTag(info, 'dtvM');
    return found ? STATUS_SUCCESS : STATUS_NOT_FOUND;
}

// 合规切换 RTADDR_REG（保留 TE / QIE / IRE / CFI 位，避免关闭硬件功能）
static NTSTATUS SetRootTablePointerSafe(UINT64 rtaddr)
{
    *(volatile UINT64*)(g_Vtd.Regs + VTD_REG_RTADDR) = rtaddr;
    UINT32 gsts = *(volatile UINT32*)(g_Vtd.Regs + VTD_REG_GSTS);
    UINT32 baseCmd = gsts & VTD_GCMD_PRESERVE_MASK;

    *(volatile UINT32*)(g_Vtd.Regs + VTD_REG_GCMD) = baseCmd | VTD_GCMD_SRTP;
    (VOID)*(volatile UINT64*)(g_Vtd.Regs + VTD_REG_RTADDR); // 强制刷写 posted MMIO

    for (UINT32 i = 0; i < 1000000; i++) {
        if (*(volatile UINT32*)(g_Vtd.Regs + VTD_REG_GSTS) & VTD_GSTS_RTPS) {
            return STATUS_SUCCESS;
        }
        _mm_pause();
    }

    DbgPrint("[VT-d] 等待 RTPS 置位超时!\n");
    return STATUS_TIMEOUT;
}

// 通过当前正在运行的 Queued Invalidation (QI) 队列提交刷新描述符并等待硬件确认
static NTSTATUS SubmitQiInvalidate(const VTD_QI_DESC* descs, UINT32 count)
{
    if (!g_Vtd.IqVa || !g_Vtd.QiStatusVa) {
        return STATUS_DEVICE_NOT_READY;
    }

    SIZE_T needBytes = (SIZE_T)(count + 1) * sizeof(VTD_QI_DESC);
    SIZE_T mask = g_Vtd.IqBytes - 1;

    UINT64 iqh = *(volatile UINT64*)(g_Vtd.Regs + VTD_REG_IQH) & mask;
    UINT64 iqt = *(volatile UINT64*)(g_Vtd.Regs + VTD_REG_IQT) & mask;
    SIZE_T used = (SIZE_T)((iqt - iqh) & mask);
    SIZE_T freeBytes = g_Vtd.IqBytes - sizeof(VTD_QI_DESC) - used;

    if (freeBytes < needBytes) {
        DbgPrint("[VT-d] QI 队列空间不足 (used=%Iu free=%Iu need=%Iu)\n", used, freeBytes, needBytes);
        return STATUS_DEVICE_BUSY;
    }

    UINT32 seq = ++g_Vtd.QiSeq;
    volatile UINT32* statusPtr = (volatile UINT32*)g_Vtd.QiStatusVa;
    *statusPtr = seq - 1;
    FlushCacheRange(g_Vtd.QiStatusVa, sizeof(UINT32));

    UINT64 curTail = iqt;
    for (UINT32 i = 0; i < count; i++) {
        PVTD_QI_DESC slot = (PVTD_QI_DESC)(g_Vtd.IqVa + curTail);
        *slot = descs[i];
        FlushCacheRange(slot, sizeof(VTD_QI_DESC));
        curTail = (curTail + sizeof(VTD_QI_DESC)) & mask;
    }

    // 追加 Wait Descriptor (Type=5, SW=1, FN=1) 保证前面刷新指令全部完成
    PVTD_QI_DESC waitSlot = (PVTD_QI_DESC)(g_Vtd.IqVa + curTail);
    waitSlot->Lo = 0x65ULL | ((UINT64)seq << 32);
    waitSlot->Hi = g_Vtd.QiStatusPa & ~0x3ULL;
    FlushCacheRange(waitSlot, sizeof(VTD_QI_DESC));
    curTail = (curTail + sizeof(VTD_QI_DESC)) & mask;

    // 写 IQT_REG 门铃通知硬件执行
    *(volatile UINT64*)(g_Vtd.Regs + VTD_REG_IQT) = curTail;

    for (UINT32 i = 0; i < 2000000; i++) {
        UINT32 fsts = *(volatile UINT32*)(g_Vtd.Regs + VTD_REG_FSTS);
        if (fsts & VTD_FSTS_QI_ERR_MASK) {
            DbgPrint("[VT-d] QI 刷新报错! FSTS=0x%X\n", fsts);
            return STATUS_UNSUCCESSFUL;
        }
        if (*statusPtr == seq) {
            return STATUS_SUCCESS;
        }
        _mm_pause();
    }

    DbgPrint("[VT-d] 等待 QI 刷新完成超时! IQH=0x%llX IQT=0x%llX seq=%u got=%u\n",
        *(volatile UINT64*)(g_Vtd.Regs + VTD_REG_IQH),
        *(volatile UINT64*)(g_Vtd.Regs + VTD_REG_IQT),
        seq, *statusPtr);
    return STATUS_TIMEOUT;
}

static NTSTATUS InvalidateContextAndIotlb(BOOLEAN globalCtx, UINT16 sid, UINT16 did, BOOLEAN psi, UINT64 physAddr)
{
    VTD_QI_DESC descs[2] = { 0 };

    // Context-Cache Invalidate Descriptor (Type=1)
    if (globalCtx) {
        descs[0].Lo = 0x11ULL; // G=01b Global
        descs[0].Hi = 0;
    } else {
        descs[0].Lo = 0x31ULL | ((UINT64)did << 16) | ((UINT64)sid << 32); // G=11b Device-selective
        descs[0].Hi = 0;
    }

    // IOTLB Invalidate Descriptor (Type=2, DW=1, DR=1)
    if (psi && g_Vtd.PsiSupported) {
        descs[1].Lo = 0xF2ULL | ((UINT64)did << 16); // G=11b Page-selective
        descs[1].Hi = physAddr & ~0xFFFULL;          // AM=0 (4KB), IH=0
    } else if (globalCtx) {
        descs[1].Lo = 0xD2ULL; // G=01b Global
        descs[1].Hi = 0;
    } else {
        descs[1].Lo = 0xE2ULL | ((UINT64)did << 16); // G=10b Domain-selective
        descs[1].Hi = 0;
    }

    return SubmitQiInvalidate(descs, 2);
}

static NTSTATUS InvalidateIotlbOnly(UINT16 did, BOOLEAN psi, UINT64 physAddr)
{
    VTD_QI_DESC desc = { 0 };

    if (psi && g_Vtd.PsiSupported) {
        desc.Lo = 0xF2ULL | ((UINT64)did << 16);
        desc.Hi = physAddr & ~0xFFFULL;
    } else {
        desc.Lo = 0xE2ULL | ((UINT64)did << 16);
        desc.Hi = 0;
    }

    return SubmitQiInvalidate(&desc, 1);
}

// 静默清除残留 FRCD 槽位与 PFO 溢出位（供初始化和恢复 FECTL 前调用）
static VOID ClearAllFaultsSilent(VOID)
{
    if (!g_Vtd.Regs) {
        return;
    }

    for (UINT32 pass = 0; pass < 4; pass++) {
        BOOLEAN anyCleared = FALSE;
        for (UINT32 i = 0; i < g_Vtd.Nfr; i++) {
            UINT32 off = g_Vtd.Fro + i * 16;
            UINT64 hi = *(volatile UINT64*)(g_Vtd.Regs + off + 8);
            if (hi & (1ULL << 63)) {
                *(volatile UINT32*)(g_Vtd.Regs + off + 12) = (1U << 31); // W1C F 位
                anyCleared = TRUE;
            }
        }
        UINT32 fsts = *(volatile UINT32*)(g_Vtd.Regs + VTD_REG_FSTS);
        if (fsts & 1U) {
            *(volatile UINT32*)(g_Vtd.Regs + VTD_REG_FSTS) = 1U; // W1C PFO 位
            anyCleared = TRUE;
        }
        (VOID)*(volatile UINT32*)(g_Vtd.Regs + VTD_REG_FSTS); // 刷写 posted MMIO
        if (!anyCleared) {
            break;
        }
    }
}

// 懒加载初始化：只在第一次 Attach/Protect 时构建 512GB 1:1 SLPT 与克隆根表
static NTSTATUS VtdEnsureInitialized(VOID)
{
    if (g_Vtd.Initialized) {
        return STATUS_SUCCESS;
    }

    UINT64 drhdBase = 0;
    NTSTATUS status = FindPrimaryDrhdBase(&drhdBase);
    if (!NT_SUCCESS(status)) {
        DbgPrint("[VT-d] 未找到 INCLUDE_PCI_ALL 的 DRHD 单元!\n");
        return status;
    }

    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)drhdBase;
    PUCHAR regs = (PUCHAR)MmMapIoSpace(pa, PAGE_SIZE, MmNonCached);
    if (!regs) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    UINT64 cap    = *(volatile UINT64*)(regs + VTD_REG_CAP);
    UINT64 ecap   = *(volatile UINT64*)(regs + VTD_REG_ECAP);
    UINT32 gsts   = *(volatile UINT32*)(regs + VTD_REG_GSTS);
    UINT64 rtaddr = *(volatile UINT64*)(regs + VTD_REG_RTADDR);
    UINT64 iqa    = *(volatile UINT64*)(regs + VTD_REG_IQA);

    // 基础安全校验
    if (((cap >> 8) & 0x4) == 0 || ((cap >> 34) & 0x3) != 0x3) {
        DbgPrint("[VT-d] 硬件不支持 4 级页表或 2MB/1GB 大页 (CAP=0x%llX)\n", cap);
        MmUnmapIoSpace(regs, PAGE_SIZE);
        return STATUS_NOT_SUPPORTED;
    }
    if (((rtaddr >> 10) & 0x3) != 0 || (gsts & VTD_GSTS_TES) == 0 || (gsts & VTD_GSTS_QIES) == 0) {
        DbgPrint("[VT-d] 当前状态不符合预期 (GSTS=0x%X RTADDR=0x%llX)\n", gsts, rtaddr);
        MmUnmapIoSpace(regs, PAGE_SIZE);
        return STATUS_NOT_SUPPORTED;
    }
    if ((iqa >> 11) & 1) {
        DbgPrint("[VT-d] 暂不支持 256-bit QI 描述符 (IQA=0x%llX)\n", iqa);
        MmUnmapIoSpace(regs, PAGE_SIZE);
        return STATUS_NOT_SUPPORTED;
    }

    g_Vtd.DrhdBase       = drhdBase;
    g_Vtd.Regs           = regs;
    g_Vtd.Cap            = cap;
    g_Vtd.Ecap           = ecap;
    g_Vtd.Fro            = (UINT32)(((cap >> 24) & 0x3FF) * 16);
    g_Vtd.Nfr            = (UINT32)(((cap >> 40) & 0xFF) + 1);
    g_Vtd.PsiSupported   = ((cap >> 39) & 1) != 0;
    g_Vtd.OriginalRtAddr = rtaddr;
    g_Vtd.IqPhysBase     = iqa & ~0xFFFULL;
    g_Vtd.IqBytes        = (SIZE_T)PAGE_SIZE << (iqa & 0x7);

    // 映射 QI 队列缓冲区
    PHYSICAL_ADDRESS iqPa;
    iqPa.QuadPart = (LONGLONG)g_Vtd.IqPhysBase;
    PVOID iqVa = MmGetVirtualForPhysical(iqPa);
    if (iqVa) {
        g_Vtd.IqVa = (PUCHAR)iqVa;
        g_Vtd.IqNeedsUnmap = FALSE;
    } else {
        g_Vtd.IqVa = (PUCHAR)MmMapIoSpace(iqPa, g_Vtd.IqBytes, MmCached);
        g_Vtd.IqNeedsUnmap = TRUE;
    }
    if (!g_Vtd.IqVa) {
        DbgPrint("[VT-d] 映射 QI 队列 0x%llX 失败!\n", g_Vtd.IqPhysBase);
        MmUnmapIoSpace(regs, PAGE_SIZE);
        g_Vtd.Regs = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    g_Vtd.QiStatusVa = AllocTrackedPage(&g_Vtd.QiStatusPa);
    g_Vtd.NewRootVa  = (PVTD_ROOT_ENTRY)AllocTrackedPage(&g_Vtd.NewRootPa);
    g_Vtd.SlptPml4Va = (PUINT64)AllocTrackedPage(&g_Vtd.SlptPml4Pa);
    g_Vtd.SlptPdptVa = (PUINT64)AllocTrackedPage(&g_Vtd.SlptPdptPa);

    if (!g_Vtd.QiStatusVa || !g_Vtd.NewRootVa || !g_Vtd.SlptPml4Va || !g_Vtd.SlptPdptVa) {
        DbgPrint("[VT-d] 分配页表连续物理内存失败!\n");
        VtdUnload();
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    // 完整克隆系统原有的 4KB 根表
    status = ReadPhysicalPageSafe(rtaddr & ~0xFFFULL, g_Vtd.NewRootVa, PAGE_SIZE);
    if (!NT_SUCCESS(status)) {
        DbgPrint("[VT-d] 克隆原始根表 0x%llX 失败 (Status=0x%X)\n", rtaddr, status);
        VtdUnload();
        return status;
    }

    // 构建 512GB 1:1 恒等映射（PML4[0] -> PDPT[0..511] 各 1GB 大页）
    for (UINT64 i = 0; i < 512; i++) {
        g_Vtd.SlptPdptVa[i] = (i << 30) | VTD_PTE_RW | VTD_PTE_SP;
    }
    g_Vtd.SlptPml4Va[0] = (g_Vtd.SlptPdptPa & ~0xFFFULL) | VTD_PTE_RW;

    FlushCacheRange(g_Vtd.SlptPdptVa, PAGE_SIZE);
    FlushCacheRange(g_Vtd.SlptPml4Va, PAGE_SIZE);
    FlushCacheRange(g_Vtd.NewRootVa, PAGE_SIZE);

    // 保存原始 FECTL 并先屏蔽故障中断，再清理残留故障，避免拦截 DMA 后触发 Windows 0xE6 蓝屏
    g_Vtd.OriginalFectl = *(volatile UINT32*)(regs + VTD_REG_FECTL);
    g_Vtd.FectlMasked   = FALSE;
    if ((g_Vtd.OriginalFectl & VTD_FECTL_IM) == 0) {
        *(volatile UINT32*)(regs + VTD_REG_FECTL) = VTD_FECTL_IM;
        (VOID)*(volatile UINT32*)(regs + VTD_REG_FECTL);
        g_Vtd.FectlMasked = TRUE;
    }
    ClearAllFaultsSilent();

    g_Vtd.Initialized = TRUE;
    DbgPrint("[VT-d] 引擎初始化成功! DRHD=0x%llX 原RT=0x%llX 新RT=0x%llX SLPT=0x%llX FRO=0x%X NFR=%u 原FECTL=0x%X 新FECTL=0x%X\n",
        g_Vtd.DrhdBase, g_Vtd.OriginalRtAddr, g_Vtd.NewRootPa, g_Vtd.SlptPml4Pa,
        g_Vtd.Fro, g_Vtd.Nfr, g_Vtd.OriginalFectl,
        *(volatile UINT32*)(regs + VTD_REG_FECTL));

    return STATUS_SUCCESS;
}

NTSTATUS VtdAttachBdf(UINT8 bus, UINT8 dev, UINT8 func)
{
    if (dev >= 32 || func >= 8) {
        return STATUS_INVALID_PARAMETER;
    }

    NTSTATUS status = VtdEnsureInitialized();
    if (!NT_SUCCESS(status)) {
        return status;
    }

    // 为目标总线独立克隆一份上下文表，绝不污染原始共享表
    if (!g_Vtd.BusCtxVa[bus]) {
        UINT64 newCtxPa = 0;
        PVTD_CONTEXT_ENTRY newCtxVa = (PVTD_CONTEXT_ENTRY)AllocTrackedPage(&newCtxPa);
        if (!newCtxVa) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        UINT64 origCtp = g_Vtd.NewRootVa[bus].Lo & ~0xFFFULL;
        if (g_Vtd.NewRootVa[bus].Lo & 1ULL) {
            status = ReadPhysicalPageSafe(origCtp, newCtxVa, PAGE_SIZE);
            if (!NT_SUCCESS(status)) {
                DbgPrint("[VT-d] 复制 Bus %02X 上下文表 0x%llX 失败!\n", bus, origCtp);
                return status;
            }
        }

        g_Vtd.BusCtxVa[bus] = newCtxVa;
        FlushCacheRange(newCtxVa, PAGE_SIZE);

        g_Vtd.NewRootVa[bus].Lo = (newCtxPa & ~0xFFFULL) | 1ULL;
        g_Vtd.NewRootVa[bus].Hi = 0;
        FlushCacheRange(&g_Vtd.NewRootVa[bus], sizeof(VTD_ROOT_ENTRY));
    }

    UINT32 devfn = ((UINT32)dev << 3) | func;

    // 仅将目标设备从 TT=2(PT) 切到 TT=0(SLPT), AW=2(48-bit), DID=1
    PVTD_CONTEXT_ENTRY ce = &g_Vtd.BusCtxVa[bus][devfn];
    ce->Lo = (g_Vtd.SlptPml4Pa & ~0xFFFULL) | 1ULL; // Present=1, FPD=0, TT=0
    ce->Hi = 2ULL | ((UINT64)VTD_PROTECT_DID << 8);  // AW=2, DID=1
    FlushCacheRange(ce, sizeof(VTD_CONTEXT_ENTRY));

    if (!g_Vtd.TableSwitched) {
        status = SetRootTablePointerSafe(g_Vtd.NewRootPa);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        g_Vtd.TableSwitched = TRUE;
        status = InvalidateContextAndIotlb(TRUE, 0, 0, FALSE, 0);
    } else {
        // 切换设备时做全局刷新，避免硬件缓存仍保留旧的 DID=0 直通表项
        status = InvalidateContextAndIotlb(TRUE, 0, 0, FALSE, 0);
    }

    DbgPrint("[VT-d] 已将设备 %02X:%02X.%X 挂载至 1:1 SLPT (DID=%u, Status=0x%X)\n",
        bus, dev, func, VTD_PROTECT_DID, status);
    return status;
}

NTSTATUS VtdProtectPhysicalPage(UINT8 bus, UINT8 dev, UINT8 func, UINT64 physAddr)
{
    if (physAddr >= VTD_MAX_PHYS_ADDR) {
        DbgPrint("[VT-d] 物理地址 0x%llX 超出 39-bit 范围!\n", physAddr);
        return STATUS_INVALID_PARAMETER;
    }

    NTSTATUS status = VtdAttachBdf(bus, dev, func);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    UINT64 alignedPa = physAddr & ~0xFFFULL;
    UINT32 pdptIdx   = (UINT32)((alignedPa >> 30) & 0x1FF);
    UINT32 pdIdx     = (UINT32)((alignedPa >> 21) & 0x1FF);
    UINT32 ptIdx     = (UINT32)((alignedPa >> 12) & 0x1FF);
    BOOLEAN didSplit = FALSE;

    // 1. 若当前为 1GB 大页，拆成 512 个 2MB 大页
    if (g_Vtd.SlptPdptVa[pdptIdx] & VTD_PTE_SP) {
        UINT64 pdPa = 0;
        PUINT64 pdVa = (PUINT64)AllocTrackedPage(&pdPa);
        if (!pdVa) return STATUS_INSUFFICIENT_RESOURCES;

        UINT64 base1G = (UINT64)pdptIdx << 30;
        for (UINT64 i = 0; i < 512; i++) {
            pdVa[i] = (base1G | (i << 21)) | VTD_PTE_RW | VTD_PTE_SP;
        }
        FlushCacheRange(pdVa, PAGE_SIZE);

        g_Vtd.SlptPdptVa[pdptIdx] = (pdPa & ~0xFFFULL) | VTD_PTE_RW;
        FlushCacheRange(&g_Vtd.SlptPdptVa[pdptIdx], sizeof(UINT64));
        didSplit = TRUE;
    }

    PUINT64 pdVa = (PUINT64)FindTrackedVirtByPa(g_Vtd.SlptPdptVa[pdptIdx]);
    if (!pdVa) return STATUS_INTERNAL_ERROR;

    // 2. 若当前为 2MB 大页，拆成 512 个 4KB 标准页
    if (pdVa[pdIdx] & VTD_PTE_SP) {
        UINT64 ptPa = 0;
        PUINT64 ptVa = (PUINT64)AllocTrackedPage(&ptPa);
        if (!ptVa) return STATUS_INSUFFICIENT_RESOURCES;

        UINT64 base2M = ((UINT64)pdptIdx << 30) | ((UINT64)pdIdx << 21);
        for (UINT64 i = 0; i < 512; i++) {
            ptVa[i] = (base2M | (i << 12)) | VTD_PTE_RW;
        }
        FlushCacheRange(ptVa, PAGE_SIZE);

        pdVa[pdIdx] = (ptPa & ~0xFFFULL) | VTD_PTE_RW;
        FlushCacheRange(&pdVa[pdIdx], sizeof(UINT64));
        didSplit = TRUE;
    }

    PUINT64 ptVa = (PUINT64)FindTrackedVirtByPa(pdVa[pdIdx]);
    if (!ptVa) return STATUS_INTERNAL_ERROR;

    // 3. 将目标 4KB 页清零（R=0, W=0），阻断该设备对该页的任何 DMA 读写
    ptVa[ptIdx] = 0;
    FlushCacheRange(&ptVa[ptIdx], sizeof(UINT64));

    // 发生拆分时刷新整个 DID=1 的 IOTLB；未拆分时精准按 4KB 页刷新 (PSI)
    status = InvalidateIotlbOnly((UINT16)VTD_PROTECT_DID, !didSplit, alignedPa);

    DbgPrint("[VT-d] 已封锁物理页 0x%llX (设备 %02X:%02X.%X | 拆分=%s | Status=0x%X)\n",
        alignedPa, bus, dev, func, didSplit ? "是" : "否", status);
    return status;
}

NTSTATUS VtdDumpAndClearFaults(PVTD_FAULT_REPORT outReport)
{
    if (outReport) {
        RtlZeroMemory(outReport, sizeof(*outReport));
    }

    if (!g_Vtd.Initialized || !g_Vtd.Regs) {
        DbgPrint("[VT-d] 引擎尚未初始化，无故障记录。\n");
        return STATUS_SUCCESS;
    }

    UINT32 fsts = *(volatile UINT32*)(g_Vtd.Regs + VTD_REG_FSTS);
    DbgPrint("[VT-d] 当前 FSTS=0x%X (PPF=%u PFO=%u IQE=%u)\n",
        fsts, (fsts >> 1) & 1, fsts & 1, (fsts >> 4) & 1);

    if (outReport) {
        outReport->Initialized = 1;
        outReport->Fsts = fsts;
        outReport->Nfr = g_Vtd.Nfr;
    }

    UINT32 found = 0;
    UINT32 stored = 0;
    for (UINT32 i = 0; i < g_Vtd.Nfr; i++) {
        UINT32 off = g_Vtd.Fro + i * 16;
        UINT64 lo = *(volatile UINT64*)(g_Vtd.Regs + off);
        UINT64 hi = *(volatile UINT64*)(g_Vtd.Regs + off + 8);

        if (hi & (1ULL << 63)) { // Fault 位 (总 bit 127)
            UINT16 sid    = (UINT16)(hi & 0xFFFF);
            UINT8  bus    = (UINT8)(sid >> 8);
            UINT8  dev    = (UINT8)((sid >> 3) & 0x1F);
            UINT8  func   = (UINT8)(sid & 0x7);
            UINT8  isRead = (UINT8)((hi >> 62) & 1);    // T 位 (总 bit 126)
            UINT8  reason = (UINT8)((hi >> 32) & 0xFF); // FR 位 (总 bits 103:96)
            UINT64 addr   = lo & ~0xFFFULL;
            found++;

            if (outReport && stored < VTD_MAX_FAULT_RECORDS) {
                PVTD_FAULT_RECORD rec = &outReport->Records[stored++];
                rec->Address   = addr;
                rec->SourceId  = sid;
                rec->Bus       = bus;
                rec->Dev       = dev;
                rec->Func      = func;
                rec->IsRead    = isRead;
                rec->Reason    = reason;
                rec->SlotIndex = (UINT8)i;
            }

            DbgPrint("[VT-d] 拦截到非法 DMA! 源设备=%02X:%02X.%X | 类型=%s | 原因=0x%X | 物理地址=0x%llX\n",
                bus, dev, func, isRead ? "读(Read)" : "写(Write)", reason, addr);

            // W1C 清除该 Fault 记录
            *(volatile UINT32*)(g_Vtd.Regs + off + 12) = (1U << 31);
        }
    }

    if (fsts & 1U) {
        *(volatile UINT32*)(g_Vtd.Regs + VTD_REG_FSTS) = 1U; // 清除 PFO
    }
    (VOID)*(volatile UINT32*)(g_Vtd.Regs + VTD_REG_FSTS); // 刷写 posted MMIO

    if (outReport) {
        outReport->TotalFaults   = found;
        outReport->ReturnedCount = stored;
    }

    if (found == 0) {
        DbgPrint("[VT-d] 暂无被拦截的 DMA 故障记录。\n");
    }
    return STATUS_SUCCESS;
}

VOID VtdFreeTestPage(VOID)
{
    if (g_TestPageVa) {
        MmFreeContiguousMemory(g_TestPageVa);
        g_TestPageVa = NULL;
        g_TestPagePa = 0;
        DbgPrint("[VT-d] 已释放测试物理页。\n");
    }
}

NTSTATUS VtdAllocTestPage(UINT64* outPhysAddr)
{
    if (!outPhysAddr) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!g_TestPageVa) {
        PHYSICAL_ADDRESS maxPa;
        maxPa.QuadPart = (LONGLONG)(VTD_MAX_PHYS_ADDR - 1);
        g_TestPageVa = MmAllocateContiguousMemory(PAGE_SIZE, maxPa);
        if (!g_TestPageVa) {
            DbgPrint("[VT-d] 分配测试物理页失败!\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        g_TestPagePa = (UINT64)MmGetPhysicalAddress(g_TestPageVa).QuadPart;
    }

    // 每次调用重置魔数并刷出 CPU 缓存，确保内存端立即可见
    RtlZeroMemory(g_TestPageVa, PAGE_SIZE);
    RtlCopyMemory(g_TestPageVa, g_TestCanary, sizeof(g_TestCanary));
    PUINT64 qwords = (PUINT64)((PUCHAR)g_TestPageVa + 0x20);
    for (UINT32 i = 0; i < (PAGE_SIZE - 0x20) / sizeof(UINT64); i++) {
        qwords[i] = 0x1122334455667788ULL;
    }
    FlushCacheRange(g_TestPageVa, PAGE_SIZE);

    *outPhysAddr = g_TestPagePa;
    DbgPrint("[VT-d] 测试物理页就绪 | PA=0x%llX | VA=%p | 内容=\"%s\"\n",
        g_TestPagePa, g_TestPageVa, g_TestCanary);
    return STATUS_SUCCESS;
}

NTSTATUS VtdCheckTestPage(PVTD_TEST_PAGE_REPORT outReport)
{
    if (outReport) {
        RtlZeroMemory(outReport, sizeof(*outReport));
    }

    if (!g_TestPageVa) {
        DbgPrint("[VT-d] 尚未分配测试物理页，请先运行 testalloc。\n");
        return outReport ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
    }

    FlushCacheRange(g_TestPageVa, PAGE_SIZE);

    BOOLEAN headerOk = (RtlCompareMemory(g_TestPageVa, g_TestCanary, sizeof(g_TestCanary)) == sizeof(g_TestCanary));
    BOOLEAN bodyOk = TRUE;
    UINT32 firstBadOffset = 0;
    UINT64 firstBadValue = 0;

    PUINT64 qwords = (PUINT64)((PUCHAR)g_TestPageVa + 0x20);
    for (UINT32 i = 0; i < (PAGE_SIZE - 0x20) / sizeof(UINT64); i++) {
        if (qwords[i] != 0x1122334455667788ULL) {
            bodyOk = FALSE;
            firstBadOffset = 0x20 + i * (UINT32)sizeof(UINT64);
            firstBadValue = qwords[i];
            break;
        }
    }

    PUCHAR b = (PUCHAR)g_TestPageVa;
    if (outReport) {
        outReport->Allocated       = 1;
        outReport->HeaderOk        = headerOk ? 1 : 0;
        outReport->BodyOk          = bodyOk ? 1 : 0;
        outReport->PhysicalAddress = g_TestPagePa;
        outReport->FirstBadOffset  = firstBadOffset;
        outReport->FirstBadValue   = firstBadValue;
        RtlCopyMemory(outReport->FirstBytes, b, sizeof(outReport->FirstBytes));
        RtlCopyMemory(outReport->CanaryText, b, sizeof(outReport->CanaryText) - 1);
        outReport->CanaryText[sizeof(outReport->CanaryText) - 1] = '\0';
    }

    DbgPrint("[VT-d] 测试页校验 | PA=0x%llX | 头部=%s | 填充区=%s | 前8字节=%02X %02X %02X %02X %02X %02X %02X %02X\n",
        g_TestPagePa,
        headerOk ? "完好" : "被篡改!",
        bodyOk ? "完好" : "被篡改!",
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    return STATUS_SUCCESS;
}

VOID VtdUnload(VOID)
{
    if (g_Vtd.TableSwitched && g_Vtd.Regs) {
        DbgPrint("[VT-d] 正在回滚原始根表 0x%llX ...\n", g_Vtd.OriginalRtAddr);
        SetRootTablePointerSafe(g_Vtd.OriginalRtAddr);
        InvalidateContextAndIotlb(TRUE, 0, 0, FALSE, 0);
        g_Vtd.TableSwitched = FALSE;
    }

    // 必须在切回原始根表并确认无残留故障后再恢复 FECTL，避免补发中断引发蓝屏
    if (g_Vtd.FectlMasked && g_Vtd.Regs) {
        ClearAllFaultsSilent();
        UINT32 fsts = *(volatile UINT32*)(g_Vtd.Regs + VTD_REG_FSTS);
        if ((fsts & 0x3U) == 0) { // PPF=0 且 PFO=0
            *(volatile UINT32*)(g_Vtd.Regs + VTD_REG_FECTL) = (g_Vtd.OriginalFectl & VTD_FECTL_IM);
            (VOID)*(volatile UINT32*)(g_Vtd.Regs + VTD_REG_FECTL);
        } else {
            DbgPrint("[VT-d] 仍有残留故障状态 (FSTS=0x%X)，跳过恢复 FECTL 以防蓝屏\n", fsts);
        }
        g_Vtd.FectlMasked = FALSE;
    }

    if (g_Vtd.IqVa && g_Vtd.IqNeedsUnmap) {
        MmUnmapIoSpace(g_Vtd.IqVa, g_Vtd.IqBytes);
        g_Vtd.IqVa = NULL;
    }

    for (UINT32 i = 0; i < g_Vtd.AllocCount; i++) {
        if (g_Vtd.AllocPages[i].Va) {
            MmFreeContiguousMemory(g_Vtd.AllocPages[i].Va);
            g_Vtd.AllocPages[i].Va = NULL;
        }
    }
    g_Vtd.AllocCount = 0;

    if (g_Vtd.Regs) {
        MmUnmapIoSpace(g_Vtd.Regs, PAGE_SIZE);
        g_Vtd.Regs = NULL;
    }

    RtlZeroMemory(&g_Vtd, sizeof(g_Vtd));
    DbgPrint("[VT-d] 已安全回滚并释放全部资源。\n");
}

// =========================================================================
// 阶段一：只读探测
// =========================================================================

NTSTATUS VtdProbeHardware(VOID)
{
    UINT64 drhdBase = 0;
    if (!NT_SUCCESS(FindPrimaryDrhdBase(&drhdBase))) {
        DbgPrint("[VT-d] 未找到 DRHD 硬件单元。\n");
        return STATUS_NOT_FOUND;
    }

    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)drhdBase;
    PUCHAR regs = (PUCHAR)MmMapIoSpace(pa, PAGE_SIZE, MmNonCached);
    if (regs) {
        UINT32 gsts   = *(volatile UINT32*)(regs + VTD_REG_GSTS);
        UINT32 fectl  = *(volatile UINT32*)(regs + VTD_REG_FECTL);
        UINT64 rtaddr = *(volatile UINT64*)(regs + VTD_REG_RTADDR);
        DbgPrint("[VT-d] 探测就绪 | 主DRHD=0x%llX | GSTS=0x%X (TES=%u QIES=%u IRES=%u) | RTADDR=0x%llX | FECTL=0x%X\n",
            drhdBase, gsts, (gsts >> 31) & 1, (gsts >> 26) & 1, (gsts >> 25) & 1, rtaddr, fectl);
        MmUnmapIoSpace(regs, PAGE_SIZE);
    }
    return STATUS_SUCCESS;
}