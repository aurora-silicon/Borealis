# SPDX-License-Identifier: MIT
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('Audit', 'Apply')]
    [string]$Mode,

    [Parameter(Mandatory = $true)]
    [string]$StorePath,

    [Parameter(Mandatory = $true)]
    [string]$EspRoot,

    [Parameter(Mandatory = $true)]
    [string]$WindowsRoot,

    [Parameter(Mandatory = $true)]
    [Guid]$DiskGuid,

    [Parameter(Mandatory = $true)]
    [Guid]$EspGuid,

    [Parameter(Mandatory = $true)]
    [Guid]$WindowsGuid
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Assert-Result {
    param(
        [Parameter(Mandatory = $true)]$Result,
        [Parameter(Mandatory = $true)][string]$Operation
    )

    if ($null -eq $Result -or -not [bool]$Result.ReturnValue) {
        throw "$Operation failed"
    }
    return $Result
}

function Get-DriveLetter {
    param([Parameter(Mandatory = $true)][string]$Root)

    $fullRoot = [IO.Path]::GetPathRoot([IO.Path]::GetFullPath($Root))
    if ($fullRoot -notmatch '^([A-Za-z]):\\$') {
        throw "Expected a drive-root path, got '$Root'"
    }
    return $Matches[1]
}

function Normalize-GuidText {
    param([Parameter(Mandatory = $true)]$Value)
    return ([Guid]([string]$Value)).ToString('D').ToUpperInvariant()
}

function Open-BcdObject {
    param(
        [Parameter(Mandatory = $true)]$Store,
        [Parameter(Mandatory = $true)][string]$Id
    )

    $opened = Assert-Result -Result ($Store.OpenObject($Id)) -Operation "Open BCD object $Id"
    return $opened.Object
}

function Show-QualifiedDevice {
    param(
        [Parameter(Mandatory = $true)]$Object,
        [Parameter(Mandatory = $true)][UInt32]$Type,
        [Parameter(Mandatory = $true)][string]$Label
    )

    $result = $Object.GetElementWithFlags($Type, 1)
    if ($null -eq $result -or -not [bool]$result.ReturnValue) {
        Write-Host "${Label}: unavailable or not a partition device"
        return
    }

    $device = $result.Element.Device
    Write-Host ("{0}: DeviceType={1} PartitionStyle={2} DiskSignature={3} PartitionIdentifier={4}" -f
        $Label, $device.DeviceType, $device.PartitionStyle,
        $device.DiskSignature, $device.PartitionIdentifier)
}

function Set-QualifiedDevice {
    param(
        [Parameter(Mandatory = $true)]$Object,
        [Parameter(Mandatory = $true)][UInt32]$Type,
        [Parameter(Mandatory = $true)][Guid]$PartitionGuid,
        [Parameter(Mandatory = $true)][string]$Label
    )

    $result = $Object.SetQualifiedPartitionDeviceElement(
        $Type,
        1,
        ('{' + $DiskGuid.ToString('D') + '}'),
        ('{' + $PartitionGuid.ToString('D') + '}')
    )
    Assert-Result -Result $result -Operation "Set qualified BCD device $Label" | Out-Null
}

if (-not (Test-Path -LiteralPath $StorePath -PathType Leaf)) {
    throw "BCD store does not exist: $StorePath"
}

$espLetter = Get-DriveLetter -Root $EspRoot
$windowsLetter = Get-DriveLetter -Root $WindowsRoot
$espPartition = Get-Partition -DriveLetter $espLetter
$windowsPartition = Get-Partition -DriveLetter $windowsLetter
if ($espPartition.DiskNumber -ne $windowsPartition.DiskNumber) {
    throw 'ESP and Windows volumes are not on the same disk'
}

$disk = Get-Disk -Number $espPartition.DiskNumber
$actualDiskGuid = Normalize-GuidText -Value $disk.Guid
$actualEspGuid = Normalize-GuidText -Value $espPartition.Guid
$actualWindowsGuid = Normalize-GuidText -Value $windowsPartition.Guid
if ($actualDiskGuid -ne $DiskGuid.ToString('D').ToUpperInvariant()) {
    throw "GPT disk GUID mismatch: expected $DiskGuid, found $actualDiskGuid"
}
if ($actualEspGuid -ne $EspGuid.ToString('D').ToUpperInvariant()) {
    throw "ESP GUID mismatch: expected $EspGuid, found $actualEspGuid"
}
if ($actualWindowsGuid -ne $WindowsGuid.ToString('D').ToUpperInvariant()) {
    throw "Windows GUID mismatch: expected $WindowsGuid, found $actualWindowsGuid"
}

Write-Host "GPT identity proof PASS: disk=$actualDiskGuid ESP=$actualEspGuid Windows=$actualWindowsGuid"

$storeClass = [WmiClass]'\\.\root\wmi:BcdStore'
$storeResult = Assert-Result -Result ($storeClass.OpenStore($StorePath)) -Operation 'Open BCD store'
$store = $storeResult.Store
$bootManager = Open-BcdObject -Store $store -Id '{9dea862c-5cdd-4e70-acc1-f32b344d4795}'
$defaultResult = Assert-Result -Result ($bootManager.GetElement([UInt32]0x23000003)) -Operation 'Read boot-manager default object'
$loaderId = [string]$defaultResult.Element.Id
$loader = Open-BcdObject -Store $store -Id $loaderId

Show-QualifiedDevice -Object $bootManager -Type ([UInt32]0x11000001) -Label 'bootmgr.device'
Show-QualifiedDevice -Object $loader -Type ([UInt32]0x11000001) -Label 'loader.device'
Show-QualifiedDevice -Object $loader -Type ([UInt32]0x21000001) -Label 'loader.osdevice'

if ($Mode -eq 'Audit') {
    Write-Host 'AUDIT-ONLY PASS: GPT identities and BCD objects are valid; no BCD element was changed.'
    exit 0
}

Set-QualifiedDevice -Object $bootManager -Type ([UInt32]0x11000001) -PartitionGuid $EspGuid -Label 'bootmgr.device'
Set-QualifiedDevice -Object $loader -Type ([UInt32]0x11000001) -PartitionGuid $WindowsGuid -Label 'loader.device'
Set-QualifiedDevice -Object $loader -Type ([UInt32]0x21000001) -PartitionGuid $WindowsGuid -Label 'loader.osdevice'

Show-QualifiedDevice -Object $bootManager -Type ([UInt32]0x11000001) -Label 'bootmgr.device after'
Show-QualifiedDevice -Object $loader -Type ([UInt32]0x11000001) -Label 'loader.device after'
Show-QualifiedDevice -Object $loader -Type ([UInt32]0x21000001) -Label 'loader.osdevice after'
Write-Host "Qualified GPT BCD repair PASS: default loader $loaderId"
