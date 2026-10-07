/* SPDX-License-Identifier: MIT */
/* Administrator-only, read-only Control resource inspection. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include "ControlStatus.h"
static void text(const char *s) { DWORD n; WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),s,lstrlenA(s),&n,0); }
static void number(ULONGLONG v) { char s[32]; unsigned n=0; do { s[n++]=(char)('0'+v%10);v/=10; } while(v);while(n) { char c[2]={s[--n],0};text(c); } }
static void field(const char *name,ULONGLONG value) { text(name);number(value);text("\r\n"); }
void mainCRTStartup(void)
{
    static CEN_CONTROL_STATUS s;
    DWORD n=0;
    DWORD access=GENERIC_READ;
#if defined(CEN_RUN_DMA_PROBE) || defined(CEN_RUN_ROM_BOOT) || defined(CEN_RUN_RESET_ARM) || defined(CEN_RUN_RESET_REQUEST) || defined(CEN_RUN_RUNTIME_BOOT) || defined(CEN_RUN_RADIO_EXPOSE)
    access|=GENERIC_WRITE;
#endif
    HANDLE h=CreateFileW(L"\\\\.\\AppleCentauriControl",access,FILE_SHARE_READ|FILE_SHARE_WRITE,0,OPEN_EXISTING,0,0);
    if(h==INVALID_HANDLE_VALUE) { field("open_error=",GetLastError());ExitProcess(1); }
#ifdef CEN_RUN_CRASH_INFO
    {
        CEN_CRASH_INFO info;
        if(!DeviceIoControl(h,IOCTL_CEN_CONTROL_CRASH_INFO,0,0,&info,sizeof(info),&n,0)) {
            field("crash_info_error=",GetLastError());CloseHandle(h);ExitProcess(8);
        }
        CloseHandle(h);
        if(n!=sizeof(info)||info.Size!=sizeof(info)||info.Version!=1)ExitProcess(9);
        field("secondary_ipa=",info.SecondaryIpa);field("secondary_bytes=",info.SecondaryBytes);
        field("crash_offset=",info.Offset);field("crash_bytes=",info.Length);
        text("AURORA_N1_CRASH_INFO_DONE\r\n");ExitProcess(0);
    }
#endif
#ifdef CEN_RUN_RESET_REQUEST
    if(!DeviceIoControl(h,IOCTL_CEN_CONTROL_RESET_REQUEST,0,0,0,0,&n,0)) {
        field("reset_request_error=",GetLastError());CloseHandle(h);ExitProcess(7);
    }
    CloseHandle(h);text("AURORA_N1_RESET_REQUEST_ACCEPTED\r\n");ExitProcess(0);
#endif
#ifdef CEN_RUN_RADIO_EXPOSE
    text("AURORA_N1_RADIO_EXPOSE_BEGIN\r\n");
    if(!DeviceIoControl(h,IOCTL_CEN_CONTROL_EXPOSE_RADIOS,0,0,0,0,&n,0))
        field("radio_expose_error=",GetLastError());
#endif
#ifdef CEN_RUN_RUNTIME_BOOT
    text("AURORA_N1_RUNTIME_BOOT_BEGIN\r\n");
    if(!DeviceIoControl(h,IOCTL_CEN_CONTROL_RUNTIME_BOOT,0,0,0,0,&n,0))
        field("runtime_boot_error=",GetLastError());
#endif
#ifdef CEN_RUN_ROM_BOOT
    text("AURORA_N1_ROM_BOOT_BEGIN\r\n");
    if(!DeviceIoControl(h,IOCTL_CEN_CONTROL_ROM_BOOT,0,0,0,0,&n,0))
        field("rom_boot_error=",GetLastError());
#endif
#ifdef CEN_RUN_RESET_ARM
    text("AURORA_N1_RESET_ARM_READONLY_BEGIN\r\n");
    if(!DeviceIoControl(h,IOCTL_CEN_CONTROL_RESET_ARM,0,0,0,0,&n,0))
        field("reset_arm_error=",GetLastError());
#endif
#ifdef CEN_RUN_DMA_PROBE
    text("AURORA_N1_DMA_MAP_UNMAP_PROBE_NO_FIRMWARE\r\n");
    if(!DeviceIoControl(h,IOCTL_CEN_CONTROL_DMA_PROBE,0,0,0,0,&n,0))
        field("dma_probe_error=",GetLastError());
#endif
    if(!DeviceIoControl(h,IOCTL_CEN_CONTROL_STATUS,0,0,&s,sizeof(s),&n,0)) {
        field("ioctl_error=",GetLastError());CloseHandle(h);ExitProcess(2);
    }
    CloseHandle(h);
    if(n!=sizeof(s)||s.Size!=sizeof(s)||s.Version!=CEN_CONTROL_STATUS_VERSION) { text("Control status ABI mismatch\r\n");ExitProcess(3); }
    field("phase=",s.Phase);field("last_status=",s.LastStatus);
    field("pci_identity=",s.PciIdentity);field("pci_command=",s.PciCommand);
    field("bar0_bus=",s.Bar0);field("bar0_cpu=",s.CpuBar0);field("bar0_length=",s.Bar0Length);
    field("execution_stage=",s.ExecutionStage);field("image_response=",s.ImageResponse);
    field("interrupt_resources=",s.InterruptResources);
    for(unsigned i=0;i<4;i++) { field("interrupt_index=",i);field("vector=",s.Vector[i]);field("message_number=",s.MessageNumber[i]);field("message_signaled=",s.MessageSignaled[i]);field("interrupt_count=",(ULONG)s.InterruptCount[i]); }
    field("dma_status=",s.DmaStatus);field("dma_probe_count=",s.DmaProbeCount);field("dma_reuse_passed=",s.DmaReusePassed);
    for(unsigned i=0;i<3;i++) { field("dma_sid=",i+1);field("dma_address=",s.DmaAddress[i]);field("dma_ipa=",s.DmaIpa[i]);field("dma_length=",s.DmaLength[i]); }
    field("dma_batches=",s.DmaBatches);field("dma_maps=",s.DmaMaps);field("dma_unmaps=",s.DmaUnmaps);field("dma_allocations=",s.DmaAllocations);field("dma_live=",s.DmaLive);field("dma_poisoned=",s.DmaPoisoned);
    field("dma_batch_status=",(ULONG)s.DmaBatchStatus);field("dma_batch_done=",s.DmaBatchDone);field("dma_batch_count=",s.DmaBatchCount);
    field("rom_status=",s.RomStatus);field("rom_attempted=",s.RomAttempted);field("rom_published=",s.RomPublished);
    field("rom_stage=",s.RomStage);field("rom_response=",s.RomResponse);field("rom_waits=",s.RomWaits);field("rom_wakes=",s.RomWakes);
    field("rom_image_bytes=",s.RomImageBytes);field("rom_image_dma=",s.RomImageDma);field("rom_descriptor_dma=",s.RomDescriptorDma);field("rom_elapsed_100ns=",s.RomElapsed100ns);
    field("reset_arm_status=",s.ResetArmStatus);
    field("reset_backend_status=",s.ResetBackend[0]);field("reset_backend_phase=",s.ResetBackend[1]);
    field("reset_backend_count=",s.ResetBackend[2]);field("reset_backend_armed=",s.ResetBackend[3]);
    field("reset_cleanup=",s.ResetCleanup);
    field("reset_request_state=",s.ResetRequestState);field("reset_request_status=",s.ResetRequestStatus);
    field("owner_bind_count=",s.OwnerBindCount);
    field("reset_query_status=",s.ResetQueryStatus);field("reset_supported_types=",s.ResetSupportedTypes);
    field("reset_validation_status=",s.ResetValidationStatus);field("reset_size=",s.ResetSize);field("reset_version=",s.ResetVersion);field("reset_callbacks=",s.ResetCallbacks);
    field("rom_image_ipa=",s.RomImageIpa);field("rom_descriptor_ipa=",s.RomDescriptorIpa);
    for(unsigned i=0;i<s.RomTraceCount && i<16;i++) { field("rom_trace_source=",s.RomTrace[i][0]);field("rom_trace_response=",s.RomTrace[i][1]);field("rom_trace_stage=",s.RomTrace[i][2]); }
    for(unsigned i=0;i<2;i++) {
        field("radio_role=",i+1);field("radio_identity=",s.Radio[i].Identity);
        field("radio_ready=",s.Radio[i].Ready);field("radio_messages=",s.Radio[i].Messages);
        field("radio_interrupts=",s.Radio[i].Interrupts);field("radio_bar=",s.Radio[i].CpuBar);
        field("radio_bar_length=",s.Radio[i].BarLength);
        field("radio_exec=",s.Radio[i].ExecutionStage);field("radio_ipc=",s.Radio[i].IpcState);
    }
    field("runtime_status=",s.RuntimeStatus);field("runtime_phase=",s.RuntimePhase);
    field("runtime_attempted=",s.RuntimeAttempted);field("runtime_published=",s.RuntimePublished);
    field("runtime_stage=",s.RuntimeStage);field("runtime_ipc=",s.RuntimeIpc);
    field("runtime_waits=",s.RuntimeWaits);field("runtime_wakes=",s.RuntimeWakes);
    field("runtime_elapsed_100ns=",s.RuntimeElapsed100ns);field("secondary_dma=",s.SecondaryDma);
    field("secondary_bytes=",s.SecondaryBytes);field("context_dma=",s.ContextDma);
    field("cchi_main_head=",s.CchiMainHead);field("cchi_tail=",s.CchiTail);
    field("alpha_stage=",s.AlphaStage);field("beta_stage=",s.BetaStage);
    for(unsigned i=0;i<3;i++) {field("working_role=",i);field("working_bytes=",s.WorkingBytes[i]);field("working_dma=",s.WorkingDma[i]);}
    field("expose_status=",s.ExposeStatus);field("exposed_radios=",s.ExposedRadios);
    text("AURORA_N1_CONTROL_STATUS_DONE\r\n");
#ifdef CEN_RUN_DMA_PROBE
    if (s.DmaStatus || s.DmaLive || s.DmaPoisoned || !s.DmaReusePassed) ExitProcess(4);
#endif
#ifdef CEN_RUN_ROM_BOOT
    if (s.RomStatus || s.Phase!=4) ExitProcess(5);
#endif
#ifdef CEN_RUN_RESET_ARM
    if (s.ResetArmStatus || s.ResetBackend[0] || s.ResetBackend[3]!=1) ExitProcess(6);
#endif
#ifdef CEN_RUN_RUNTIME_BOOT
    if(s.RuntimeStatus || s.RuntimePhase!=9)ExitProcess(8);
#endif
#ifdef CEN_RUN_RADIO_EXPOSE
    if(s.ExposeStatus || s.ExposedRadios!=3)ExitProcess(9);
#endif
    ExitProcess(0);
}
