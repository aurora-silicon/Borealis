$keep = 'oem28.inf'
$txt = (pnputil /enum-drivers) -join "`n"
$blocks = $txt -split "`n`n"
$stale = @()
foreach ($b in $blocks) {
    if ($b -match 'Original Name:\s*appleagxgpu\.inf') {
        if ($b -match 'Published Name:\s*(oem\d+\.inf)') {
            $n = $Matches[1]
            if ($n -ne $keep) { $stale += $n }
        }
    }
}
Write-Output ("STALE_COUNT=" + $stale.Count)
foreach ($s in $stale) {
    $r = & pnputil /delete-driver $s /uninstall /force 2>&1
    if ($LASTEXITCODE -eq 0) { Write-Output ("DELETED " + $s) } else { Write-Output ("FAILED " + $s + " rc=" + $LASTEXITCODE) }
}
$after = ((pnputil /enum-drivers) -join "`n") -split "`n`n" | Where-Object { $_ -match 'Original Name:\s*appleagxgpu\.inf' }
Write-Output ("REMAINING=" + $after.Count)
foreach ($a in $after) { if ($a -match 'Published Name:\s*(oem\d+\.inf)') { Write-Output ("  KEPT " + $Matches[1]) } ; if ($a -match 'Driver Version:\s*(.+)') { Write-Output ("       ver " + $Matches[1].Trim()) } }
