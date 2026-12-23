#include <ntddk.h>
#include <wdf.h>
#include <wdm.h>
#include "Common.h"
#include "HypervisorRoutines.h"
#include "vtd.h"

static PDEVICE_OBJECT g_VtdDeviceObject = NULL;

NTSTATUS DrvCleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	UNREFERENCED_PARAMETER(DeviceObject);
	Irp->IoStatus.Status = STATUS_SUCCESS;
	Irp->IoStatus.Information = 0;
	IoCompleteRequest(Irp, IO_NO_INCREMENT);
	return STATUS_SUCCESS;
}

NTSTATUS DrvDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
	PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
	ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
	ULONG inLen = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG outLen = stack->Parameters.DeviceIoControl.OutputBufferLength;
	PVOID buf = Irp->AssociatedIrp.SystemBuffer;
	ULONG_PTR info = 0;

	if (DeviceObject == g_VtdDeviceObject)
	{
		if (code == IOCTL_VTD_ATTACH_BDF && buf != NULL && inLen >= sizeof(VTD_BDF_REQUEST))
		{
			PVTD_BDF_REQUEST req = (PVTD_BDF_REQUEST)buf;
			status = VtdAttachBdf(req->Bus, req->Dev, req->Func);
		}
		else if (code == IOCTL_VTD_PROTECT_PA && buf != NULL && inLen >= sizeof(VTD_PROTECT_REQUEST))
		{
			PVTD_PROTECT_REQUEST req = (PVTD_PROTECT_REQUEST)buf;
			status = VtdProtectPhysicalPage(req->Bus, req->Dev, req->Func, req->PhysicalAddress);
		}
		else if (code == IOCTL_VTD_DUMP_FAULTS)
		{
			if (outLen == 0)
			{
				status = VtdDumpAndClearFaults(NULL);
			}
			else if (buf != NULL && outLen >= sizeof(VTD_FAULT_REPORT))
			{
				status = VtdDumpAndClearFaults((PVTD_FAULT_REPORT)buf);
				if (NT_SUCCESS(status))
				{
					info = sizeof(VTD_FAULT_REPORT);
				}
			}
			else
			{
				status = STATUS_BUFFER_TOO_SMALL;
			}
		}
		else if (code == IOCTL_VTD_RESTORE)
		{
			VtdUnload();
			status = STATUS_SUCCESS;
		}
		else if (code == IOCTL_VTD_ALLOC_TEST_PAGE && buf != NULL && outLen >= sizeof(UINT64))
		{
			UINT64 testPa = 0;
			status = VtdAllocTestPage(&testPa);
			if (NT_SUCCESS(status))
			{
				*(UINT64*)buf = testPa;
				info = sizeof(UINT64);
			}
		}
		else if (code == IOCTL_VTD_CHECK_TEST_PAGE)
		{
			if (outLen == 0)
			{
				status = VtdCheckTestPage(NULL);
			}
			else if (buf != NULL && outLen >= sizeof(VTD_TEST_PAGE_REPORT))
			{
				status = VtdCheckTestPage((PVTD_TEST_PAGE_REPORT)buf);
				if (NT_SUCCESS(status))
				{
					info = sizeof(VTD_TEST_PAGE_REPORT);
				}
			}
			else
			{
				status = STATUS_BUFFER_TOO_SMALL;
			}
		}
	}

	Irp->IoStatus.Status = status;
	Irp->IoStatus.Information = info;
	IoCompleteRequest(Irp, IO_NO_INCREMENT);
	return status;
}

/* Main Driver Entry in the case of driver load */
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
	NTSTATUS Ntstatus = STATUS_SUCCESS;
	UINT64 Index = 0;
	PDEVICE_OBJECT DeviceObject = NULL;
	UNICODE_STRING DriverName, DosDeviceName;
	UNICODE_STRING vtdDevName, vtdSymName;

	LogInfo("Hypervisor From Scratch Loaded :)");

	RtlInitUnicodeString(&DriverName, L"\\Device\\MyHypervisorDevice");
	RtlInitUnicodeString(&DosDeviceName, L"\\DosDevices\\MyHypervisorDevice");

	Ntstatus = IoCreateDevice(DriverObject, 0, &DriverName, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &DeviceObject);

	if (Ntstatus == STATUS_SUCCESS)
	{
		for (Index = 0; Index < IRP_MJ_MAXIMUM_FUNCTION; Index++)
			DriverObject->MajorFunction[Index] = DrvUnsupported;

		LogInfo("Setting device major functions");
		DriverObject->MajorFunction[IRP_MJ_CLOSE] = DrvClose;
		DriverObject->MajorFunction[IRP_MJ_CREATE] = DrvCreate;
		DriverObject->MajorFunction[IRP_MJ_READ] = DrvRead;
		DriverObject->MajorFunction[IRP_MJ_WRITE] = DrvWrite;
		DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DrvDeviceControl;
		DriverObject->MajorFunction[IRP_MJ_CLEANUP] = DrvCleanup;

		RtlInitUnicodeString(&vtdDevName, L"\\Device\\MyVtdDevice");
		RtlInitUnicodeString(&vtdSymName, L"\\DosDevices\\MyVtdDevice");
		if (NT_SUCCESS(IoCreateDevice(DriverObject, 0, &vtdDevName, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &g_VtdDeviceObject)))
		{
			if (NT_SUCCESS(IoCreateSymbolicLink(&vtdSymName, &vtdDevName)))
			{
				DbgPrint("[VT-d] 控制设备已创建: \\\\.\\MyVtdDevice\n");
			}
			else
			{
				DbgPrint("[VT-d] 创建符号链接 \\DosDevices\\MyVtdDevice 失败!\n");
				IoDeleteDevice(g_VtdDeviceObject);
				g_VtdDeviceObject = NULL;
			}
		}
		else
		{
			DbgPrint("[VT-d] 创建控制设备 \\Device\\MyVtdDevice 失败!\n");
		}

		DriverObject->DriverUnload = DrvUnload;
		IoCreateSymbolicLink(&DosDeviceName, &DriverName);

		// 阶段一：只读探测本机 VT-d (DMAR / DRHD) 硬件信息
		// 故意不覆盖 Ntstatus，避免没有 DMAR 表时驱动加载失败
		VtdProbeHardware();
	}

	return Ntstatus;
}

/* Run in the case of driver unload to unregister the devices */
VOID DrvUnload(PDRIVER_OBJECT DriverObject)
{
	UNICODE_STRING DosDeviceName, vtdSymName;

	// 先安全回滚 VT-d 根表并释放自建页表与测试页
	VtdUnload();
	VtdFreeTestPage();

	// 必须先删后创建的 MyVtdDevice，再删原设备 MyHypervisorDevice
	if (g_VtdDeviceObject != NULL)
	{
		RtlInitUnicodeString(&vtdSymName, L"\\DosDevices\\MyVtdDevice");
		IoDeleteSymbolicLink(&vtdSymName);
		IoDeleteDevice(g_VtdDeviceObject);
		g_VtdDeviceObject = NULL;
	}

	RtlInitUnicodeString(&DosDeviceName, L"\\DosDevices\\MyHypervisorDevice");
	IoDeleteSymbolicLink(&DosDeviceName);
	if (DriverObject->DeviceObject != NULL)
	{
		IoDeleteDevice(DriverObject->DeviceObject);
	}

	LogWarning("Hypervisor From Scratch's driver unloaded");
}

/* IRP_MJ_CREATE Function handler*/
NTSTATUS DrvCreate(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	// 放行 VT-d 控制设备，避免误触发 HvVmxInitialize()
	if (DeviceObject == g_VtdDeviceObject)
	{
		Irp->IoStatus.Status = STATUS_SUCCESS;
		Irp->IoStatus.Information = 0;
		IoCompleteRequest(Irp, IO_NO_INCREMENT);
		return STATUS_SUCCESS;
	}

	LogInfo("Hypervisor From Scratch Started...");

	if (HvVmxInitialize())
	{
		LogInfo("Hypervisor From Scratch loaded successfully :)");
	}
	else
	{
		LogError("Hypervisor From Scratch was not loaded :(");
	}

	Irp->IoStatus.Status = STATUS_SUCCESS;
	Irp->IoStatus.Information = 0;
	IoCompleteRequest(Irp, IO_NO_INCREMENT);

	return STATUS_SUCCESS;
}

/* IRP_MJ_READ Function handler*/
NTSTATUS DrvRead(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	LogWarning("Not implemented yet :(");

	Irp->IoStatus.Status = STATUS_SUCCESS;
	Irp->IoStatus.Information = 0;
	IoCompleteRequest(Irp, IO_NO_INCREMENT);

	return STATUS_SUCCESS;
}

/* IRP_MJ_WRITE Function handler*/
NTSTATUS DrvWrite(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	LogWarning("Not implemented yet :(");

	Irp->IoStatus.Status = STATUS_SUCCESS;
	Irp->IoStatus.Information = 0;
	IoCompleteRequest(Irp, IO_NO_INCREMENT);

	return STATUS_SUCCESS;
}

/* IRP_MJ_CLOSE Function handler*/
NTSTATUS DrvClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	// 放行 VT-d 控制设备，避免误触发 HvTerminateVmx()
	if (DeviceObject == g_VtdDeviceObject)
	{
		Irp->IoStatus.Status = STATUS_SUCCESS;
		Irp->IoStatus.Information = 0;
		IoCompleteRequest(Irp, IO_NO_INCREMENT);
		return STATUS_SUCCESS;
	}

	LogInfo("Terminating VMX...");

	// Terminating Vmx
	HvTerminateVmx();
	LogInfo("VMX Operation turned off successfully :)");

	Irp->IoStatus.Status = STATUS_SUCCESS;
	Irp->IoStatus.Information = 0;
	IoCompleteRequest(Irp, IO_NO_INCREMENT);

	return STATUS_SUCCESS;
}

/* Unsupported message for all other IRP_MJ_* handlers */
NTSTATUS DrvUnsupported(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	LogWarning("This function is not supported :(");

	Irp->IoStatus.Status = STATUS_SUCCESS;
	Irp->IoStatus.Information = 0;
	IoCompleteRequest(Irp, IO_NO_INCREMENT);

	return STATUS_SUCCESS;
}
