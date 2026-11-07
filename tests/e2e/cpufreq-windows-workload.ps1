# Diagnostic throughput only: pin this disposable PowerShell thread, then restore it.
# Failure model: invalid/migrating affinity, non-monotonic timer or mismatched
# deterministic work must fail; nothing changes clock policy or the parent agent.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
try {
 Add-Type -TypeDefinition @'
using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
public static class AuroraCpuRate {
 [DllImport("kernel32.dll")] static extern IntPtr GetCurrentThread();
 [DllImport("kernel32.dll",SetLastError=true)] static extern UIntPtr SetThreadAffinityMask(IntPtr thread,UIntPtr mask);
 [DllImport("kernel32.dll")] static extern uint GetCurrentProcessorNumber();
 static ulong Work(int n) { ulong x=17; unchecked {for(int i=0;i<n;i++) x=x*6364136223846793005UL+1442695040888963407UL;} return x; }
 public static string Run(int cpu) {
  if(cpu<0 || cpu>9) throw new Exception("Bad CPU index");
  IntPtr thread=GetCurrentThread();
  UIntPtr old=SetThreadAffinityMask(thread,new UIntPtr(1UL<<cpu));
  if(old==UIntPtr.Zero) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
  try {
   Work(100000);
   string[] samples=new string[3];
   ulong expected=0x6d3374e58adcb511UL;
   for(int i=0;i<3;i++) {
    if(GetCurrentProcessorNumber()!=cpu) throw new Exception("Affinity mismatch before");
    long a=Stopwatch.GetTimestamp();ulong value=Work(20000000);long b=Stopwatch.GetTimestamp();
    if(b<=a || GetCurrentProcessorNumber()!=cpu) throw new Exception("Timer/affinity mismatch after");
    if(value!=expected) throw new Exception("Work mismatch");
    samples[i]=(b-a).ToString();
   }
   return "{\"cpu\":"+cpu+",\"iterations\":20000000,\"frequency\":"+Stopwatch.Frequency+",\"ticks\":["+String.Join(",",samples)+"],\"result\":\""+expected.ToString("x16")+"\"}";
  } finally { if(SetThreadAffinityMask(thread,old)==UIntPtr.Zero) throw new Exception("Affinity restore failed"); }
 }
}
'@
 $rows = @(0..9 | ForEach-Object { [AuroraCpuRate]::Run($_) | ConvertFrom-Json })
 [ordered]@{Ok=$true;ProcessArchitecture=$env:PROCESSOR_ARCHITECTURE;Samples=$rows} | ConvertTo-Json -Depth 5 -Compress
} catch {
 [ordered]@{Ok=$false;Error=$_.Exception.Message} | ConvertTo-Json -Compress
}
