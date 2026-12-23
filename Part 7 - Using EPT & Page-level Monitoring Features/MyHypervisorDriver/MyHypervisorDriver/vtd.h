#pragma once
#include <ntddk.h>

// 自定义 VT-d 控制接口 IOCTL（独立控制设备 \\.\MyVtdDevice）
#define IOCTL_VTD_ATTACH_BDF       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x901, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VTD_PROTECT_PA       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x902, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VTD_DUMP_FAULTS      CTL_CODE(FILE_DEVICE_UNKNOWN, 0x903, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VTD_RESTORE          CTL_CODE(FILE_DEVICE_UNKNOWN, 0x904, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VTD_ALLOC_TEST_PAGE  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x905, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VTD_CHECK_TEST_PAGE  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x906, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define VTD_MAX_FAULT_RECORDS 16

typedef struct _VTD_BDF_REQUEST {
    UINT8 Bus;
    UINT8 Dev;
    UINT8 Func;
    UINT8 Reserved;
} VTD_BDF_REQUEST, *PVTD_BDF_REQUEST;

typedef struct _VTD_PROTECT_REQUEST {
    UINT8  Bus;
    UINT8  Dev;
    UINT8  Func;
    UINT8  Reserved;
    UINT64 PhysicalAddress;
} VTD_PROTECT_REQUEST, *PVTD_PROTECT_REQUEST;

#pragma pack(push, 1)
typedef struct _VTD_FAULT_RECORD {
    UINT64 Address;    // 发生越权 DMA 的 4KB 对齐物理地址
    UINT16 SourceId;   // Requester ID (BDF)
    UINT8  Bus;
    UINT8  Dev;
    UINT8  Func;
    UINT8  IsRead;     // 1 = 读(Read), 0 = 写(Write)
    UINT8  Reason;     // FR 故障原因码
    UINT8  SlotIndex;  // 硬件 FRCD 槽位号
} VTD_FAULT_RECORD, *PVTD_FAULT_RECORD;

typedef struct _VTD_FAULT_REPORT {
    UINT8            Initialized;   // 1 = 引擎已初始化, 0 = 尚未初始化
    UINT8            Reserved1[3];
    UINT32           Fsts;          // 读取时的 FSTS 原值 (清除 PFO 前)
    UINT32           Nfr;           // 硬件 FRCD 槽位总数
    UINT32           TotalFaults;   // 本次检测并清除的故障总数
    UINT32           ReturnedCount; // Records[] 实际填入条数 (<= VTD_MAX_FAULT_RECORDS)
    UINT32           Reserved2;
    VTD_FAULT_RECORD Records[VTD_MAX_FAULT_RECORDS];
} VTD_FAULT_REPORT, *PVTD_FAULT_REPORT;

typedef struct _VTD_TEST_PAGE_REPORT {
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
} VTD_TEST_PAGE_REPORT, *PVTD_TEST_PAGE_REPORT;
#pragma pack(pop)

// 阶段一：只读探测（加载时运行）
NTSTATUS VtdProbeHardware(VOID);

// 阶段二：将单个 BDF 切到 512GB 1:1 恒等映射 SLPT（不阻断任何页）
NTSTATUS VtdAttachBdf(UINT8 bus, UINT8 dev, UINT8 func);

// 阶段三：按需拆分页表并封锁指定 4KB 物理页的 DMA 读写权限
NTSTATUS VtdProtectPhysicalPage(UINT8 bus, UINT8 dev, UINT8 func, UINT64 physAddr);

// 读取并清除 DRHD #2 中的 Fault 故障记录（outReport 可为 NULL）
NTSTATUS VtdDumpAndClearFaults(PVTD_FAULT_REPORT outReport);

// 阶段三辅助：分配/重置带特征魔数的 4KB 测试物理页、校验及释放
NTSTATUS VtdAllocTestPage(UINT64* outPhysAddr);
NTSTATUS VtdCheckTestPage(PVTD_TEST_PAGE_REPORT outReport);
VOID     VtdFreeTestPage(VOID);

// 安全回滚原始 RTADDR_REG 并释放所有自建页表内存
VOID VtdUnload(VOID);
