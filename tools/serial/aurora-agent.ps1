# Aurora Silicon serial agent -- Windows end of the host/guest command channel.
# Transport: \\.\COM1 (AppleSerial on ACPI\APPL8900) -> m1n1 vUART -> host.
#
# THE WIRE DROPS BYTES SILENTLY ON OVERRUN in both directions (m1n1
# hv_vuart.c drop-on-full; usb_dwc3 truncates inbound to ring space). So every
# frame is line-oriented, length-tagged and CRC32-checked, payloads are base64
# (never raw bytes, never embedded newlines), and anything that does not parse
# is dropped rather than guessed at. A desync costs one frame, not the session.
#
# Frame format, one per line, fields pipe-separated:
#   REQ|<seq>|<verb>|<idx>|<total>|<b64>|<crc32>      host -> guest
#   RSP|<seq>|<idx>|<total>|<b64>|<crc32>             guest -> host
#   ERR|<seq>|<b64 message>|<crc32>
# crc32 covers the base64 text only. idx/total are 1-based chunk counters.
#
# Verbs: PING, INFO, RUN <cmdline>, PS/PSL <script>, GET <path>, PUT <path>,
# UPDATE <staged absolute path + LF + expected SHA-256>.

$ErrorActionPreference = 'Stop'
# NOTE $PORT_NAME, not $PORT: PowerShell variables are case-insensitive, so
# $PORT and the $port SerialPort object below are ONE variable.  It happened
# to work only because the constructor reads it before the assignment lands.
$PORT_NAME = 'COM1'
$BAUD     = 115200
$CHUNK    = 400          # base64 chars per line; keep well under ring capacity
$PACE_MS  = 12           # inter-line delay when transmitting
$AGENT_VERSION = 'aurora-2026.08.03.2'
$REPLAY_LIMIT = 128      # bounded completed-request cache for safe host retries
$RUN_TIMEOUT_MS = 75000  # below the host's ordinary request deadline
$PS_TIMEOUT_MS  = 45000
$PSL_TIMEOUT_MS = 240000 # explicit `abg windows ps --slow`
$script:ReplyCache = [Collections.Specialized.OrderedDictionary]::new()
$script:CurrentRequestKey = $null

# NOTE: do NOT write [uint32]0xFFFFFFFF -- PowerShell parses 0xFFFFFFFF as
# int32 -1 and the cast throws "Value was either too large or too small".
# Verified 2026-08-01: with that bug the accumulator started at 0 and
# crc32("123456789") came out d202d277 instead of the correct cbf43926, so
# every frame would have been rejected by the host. Use decimal uint32
# literals throughout.
$CRC_INIT = [uint32]4294967295      # 0xFFFFFFFF
$CRC_POLY = [uint32]3988292384      # 0xEDB88320

function New-Crc32Table {
    $t = New-Object uint32[] 256
    for ($i = 0; $i -lt 256; $i++) {
        $c = [uint32]$i
        for ($k = 0; $k -lt 8; $k++) {
            if ($c -band 1) { $c = [uint32](($c -shr 1) -bxor $CRC_POLY) }
            else            { $c = [uint32]($c -shr 1) }
        }
        $t[$i] = $c
    }
    return $t
}
$CRCT = New-Crc32Table

function Get-Crc32([string]$Text) {
    $crc = $CRC_INIT
    foreach ($b in [Text.Encoding]::ASCII.GetBytes($Text)) {
        $crc = [uint32]($CRCT[[int](($crc -bxor $b) -band 0xFF)] -bxor ($crc -shr 8))
    }
    return ('{0:x8}' -f ([uint32]($crc -bxor $CRC_INIT)))
}

if ((Get-Crc32 '123456789') -ne 'cbf43926') {
    throw 'CRC32 startup self-test failed'
}

function To-B64([string]$s) { [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($s)) }
function From-B64([string]$s) { [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($s)) }

$port = [IO.Ports.SerialPort]::new($PORT_NAME, $BAUD, 'None', 8, 'One')
$port.ReadTimeout  = 500
$port.WriteTimeout = 5000
$port.NewLine = "`n"
$port.Open()

# TWO CHANGES ARE DELIBERATELY NOT HERE, because a version carrying both of
# them exited 1 within a second of starting, three times, and cost the channel:
#
#   $port.ReadBufferSize = 16384
#   Register-ObjectEvent -InputObject $port -EventName ErrorReceived -Action {...}
#
# They were pushed together, so neither is individually convicted. This build
# isolates the variable: it carries ONLY the ACK below. If it stays up, the
# fault is in one of the two above and they can be tried one at a time.
#
# The motivation for the buffer size stands and is worth returning to: .NET's
# default is 4096 bytes, about nineteen frames, and Invoke-Expression runs in
# this same read loop -- so while a command executes, arriving frames pile into
# that buffer and an overflow is discarded with no reply and no NAK. That is
# the "dead air" the host trace shows: six consecutive 15s idles with rx=0,
# then a burst of 25 lines once the backlog cleared.

function Send-Line([string]$line) {
    $port.WriteLine($line)
    Start-Sleep -Milliseconds $PACE_MS
}

function Save-Reply([int]$Seq, [string[]]$Lines) {
    # PUT has its own multi-frame mutation protocol and deliberately leaves
    # CurrentRequestKey unset.  RUN/PS/GET/PING are logical requests and may
    # safely replay their completed wire response when the host retries.
    if ($Seq -le 0 -or $null -eq $script:CurrentRequestKey) { return }
    if ($script:ReplyCache.Contains($Seq)) { $script:ReplyCache.Remove($Seq) }
    $script:ReplyCache.Add($Seq, @{ Key = $script:CurrentRequestKey; Lines = $Lines })
    while ($script:ReplyCache.Count -gt $REPLAY_LIMIT) { $script:ReplyCache.RemoveAt(0) }
}

# Reply, chunked. Every chunk carries its own CRC so a dropped chunk is
# identifiable rather than silently corrupting the whole response.
function Send-Reply([int]$Seq, [string]$Payload) {
    $b64 = To-B64 $Payload
    if ($b64.Length -eq 0) { $b64 = '' }
    $total = [Math]::Max(1, [Math]::Ceiling($b64.Length / $CHUNK))
    $lines = [Collections.Generic.List[string]]::new()
    for ($i = 0; $i -lt $total; $i++) {
        $piece = if ($b64.Length -eq 0) { '' } else {
            $b64.Substring($i * $CHUNK, [Math]::Min($CHUNK, $b64.Length - ($i * $CHUNK)))
        }
        $lines.Add(("RSP|{0}|{1}|{2}|{3}|{4}" -f $Seq, ($i + 1), $total, $piece, (Get-Crc32 $piece)))
    }
    foreach ($replyLine in $lines) { Send-Line $replyLine }
    Save-Reply $Seq $lines.ToArray()
}

function Send-Err([int]$Seq, [string]$Message) {
    # NEVER throw.  This is called from catch blocks, and a port write can fail
    # whenever the host is not draining (e.g. it is broken into the hypervisor).
    # Letting that escape exits the agent and loses all of its state.
    try {
        $b64 = To-B64 $Message
        $replyLine = "ERR|{0}|{1}|{2}" -f $Seq, $b64, (Get-Crc32 $b64)
        Send-Line $replyLine
        Save-Reply $Seq @($replyLine)
    } catch { }
}

function Send-UncachedErr([int]$Seq, [string]$Message) {
    # A reused sequence ID must not replace the valid cached response.
    $savedKey = $script:CurrentRequestKey
    $script:CurrentRequestKey = $null
    try { Send-Err $Seq $Message } finally { $script:CurrentRequestKey = $savedKey }
}

function Invoke-BoundedProcess(
    [string]$FileName,
    [string]$Arguments,
    [int]$TimeoutMs,
    [string]$Label
) {
    # Never execute RUN/PS in the only serial receive loop. Redirected
    # asynchronous reads avoid pipe-buffer deadlocks, and a bounded child
    # guarantees that the loop returns to PING and later requests.
    $start = [Diagnostics.ProcessStartInfo]::new()
    $start.FileName = $FileName
    $start.Arguments = $Arguments
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $process = [Diagnostics.Process]::new()
    $process.StartInfo = $start
    if (-not $process.Start()) { throw "failed to start $Label" }
    $stdout = $process.StandardOutput.ReadToEndAsync()
    $stderr = $process.StandardError.ReadToEndAsync()
    if (-not $process.WaitForExit($TimeoutMs)) {
        try { $process.Kill() } catch { }
        try { $process.WaitForExit(5000) | Out-Null } catch { }
        throw "$Label exceeded $([Math]::Round($TimeoutMs / 1000)) seconds and was terminated"
    }
    return @{
        ExitCode = $process.ExitCode
        Output = ($stdout.GetAwaiter().GetResult() + $stderr.GetAwaiter().GetResult())
    }
}

function Invoke-BoundedCmd([string]$Command, [int]$TimeoutMs) {
    # A temporary batch file preserves pipes, redirection and nested quotes
    # without reconstructing cmd.exe's unusual /C quoting rules.
    $batch = Join-Path $env:TEMP ("aurora-{0}-{1}.cmd" -f $PID, [Guid]::NewGuid().ToString('N'))
    try {
        [IO.File]::WriteAllText(
            $batch,
            "@echo off`r`n$Command`r`nexit /b %errorlevel%`r`n",
            [Text.Encoding]::Default
        )
        $quoted = '/d /s /c ""{0}""' -f $batch
        return Invoke-BoundedProcess $env:ComSpec $quoted $TimeoutMs 'RUN command'
    } finally {
        Remove-Item -LiteralPath $batch -Force -ErrorAction SilentlyContinue
    }
}

function Invoke-BoundedPowerShell([string]$Script, [int]$TimeoutMs) {
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($Script))
    $arguments = "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $encoded"
    return Invoke-BoundedProcess 'powershell.exe' $arguments $TimeoutMs 'PowerShell command'
}

# PUT reassembly state, keyed by seq.
$putPath = @{}
$putData = @{}
$putNext = @{}
$putDone = [Collections.Specialized.OrderedDictionary]::new()
$PUT_REPLAY_LIMIT = 64
# Multi-chunk request reassembly for every other verb, also keyed by seq.
# Holds the accumulated BASE64, not the decoded text -- see the receive loop.
$reqData = @{}

Write-Host "Aurora Silicon agent listening on $PORT_NAME. Ctrl+C to stop."
Send-Reply 0 "AGENT READY version=$AGENT_VERSION host=$env:COMPUTERNAME user=$env:USERNAME pid=$PID"

# RECEIVE BUFFER.  Frames are reassembled here, NOT by SerialPort.ReadLine().
#
# ReadLine() with a finite ReadTimeout throws away the bytes it has already
# consumed when it times out -- a documented .NET SerialPort defect. The old
# loop did `try { $port.ReadLine() } catch { continue }`, so any frame that did
# not arrive complete within 500 ms was half-eaten and discarded, and the next
# read returned that frame's TAIL, which fails the `REQ|` test and is dropped
# too. The frame vanished with no reply and no error -- which is exactly the
# "long commands never come back" behaviour, and exactly why it depended on
# length rather than content.
#
# ReadExisting() takes whatever has arrived and never times out, so nothing is
# ever consumed-and-lost. Lines are split here, and a partial tail simply waits
# in $rxbuf for the rest to turn up.
#
# THIS LOOP IS NOT THE IDLE-CPU PROBLEM.  MEASURED 2026-08-03; DO NOT REDO IT.
# The agent burns ~150% of a core while completely idle, and it is tempting to
# blame the poll below.  It was tried:
#
#   ReadExisting() + Start-Sleep, ~32 reads/s : 169.17 CPU-s per 120.03 wall-s (141%)
#   blocking $port.Read($buf,0,$n), ~2 reads/s: 185.36 CPU-s per 120.15 wall-s (154%)
#
# SIXTEEN TIMES fewer read syscalls did not lower the cost -- it rose slightly
# and reproducibly.  So the cost is not proportional to how often this loop
# reads, and no read strategy here can remove it.  Two further measurements say
# where it actually goes:
#   * of 45.78 CPU-s the idle agent spends per 30 s, 36.05 s is KERNEL time and
#     only 9.73 s is user time -- it is not PowerShell executing;
#   * an identical Start-Sleep loop with no serial port open costs 3.7%.
# It is the cost of having this virtual UART open at all.  AppleSerial arms a
# 20 ms periodic RX poll timer for the lifetime of D0 (AppleSerialEvtRxPollTimer)
# because \_SB.COM0's GSIV 1198 is "NOT PROVEN DELIVERABLE", and on a vUART
# every register that timer touches traps to m1n1's hypervisor.
#
# The real fix is making the RX interrupt deliverable so that fallback can stop,
# which is a driver change and needs a boot.  Do NOT just raise
# RxPollIntervalMs: draining less often than ~20 ms lets the RX FIFO overrun at
# 115200 baud, and this wire drops bytes silently on overrun -- that trades a
# hot core for corrupted frames, which is the worse bug.
$rxbuf = ''

while ($true) {
    try {
    $line = $null
    while ($true) {
        $nl = $rxbuf.IndexOf("`n")
        if ($nl -ge 0) {
            $line = $rxbuf.Substring(0, $nl).TrimEnd("`r")
            $rxbuf = $rxbuf.Substring($nl + 1)
            break
        }
        # NAMING, AND WHY IT IS NOT $chunk.  PowerShell variables are
        # CASE-INSENSITIVE, so a local named $chunk IS the $CHUNK constant
        # above.  A read loop that assigned to $chunk silently replaced the
        # 400-char reply chunk size with whatever came off the wire, and
        # Send-Reply then evaluated  $b64.Length / $CHUNK  against a frame of
        # text.  That surfaced as "Cannot convert value "REQ|...|PING|..." to
        # type System.Int32" -- the received line was the DIVISOR, not
        # something being parsed -- and as "Attempted to divide by zero"
        # whenever the read came back empty.  Cost most of an afternoon on
        # 2026-08-02.  Keep this name distinct from every constant above.
        $rxPiece = ''
        try { $rxPiece = $port.ReadExisting() } catch { $rxPiece = '' }
        if ($rxPiece.Length -gt 0) { $rxbuf += $rxPiece; continue }

        # Nothing buffered.  Do NOT use ReadChar() here: like ReadLine(), it
        # discards the byte it has already consumed when it times out, which
        # ate the leading 'R' of almost every frame.
        #
        # Mid-frame we must drain faster than the host fills m1n1's small vUART
        # RX ring (~8 kB/s, see ntasid _write_frame), or bytes are dropped and
        # the frame arrives split.  Idle, back off -- nothing is arriving.
        if ($rxbuf.Length -gt 0) { Start-Sleep -Milliseconds 1 }
        else                     { Start-Sleep -Milliseconds 20 }
    }
    if ([string]::IsNullOrWhiteSpace($line)) { continue }
    $line = $line.Trim()
    if (-not $line.StartsWith('REQ|')) { continue }       # resync: ignore junk

    $f = $line.Split('|')
    if ($f.Count -ne 7) { continue }
    $script:CurrentRequestKey = $null
    $seq = 0
    if (-not [int]::TryParse($f[1], [ref]$seq)) { continue }
    $verb = $f[2]; $idx = [int]$f[3]; $total = [int]$f[4]; $b64 = $f[5]; $crc = $f[6]

    if ((Get-Crc32 $b64) -ne $crc) { Send-Err $seq "crc mismatch on $verb chunk $idx/$total"; continue }

    # ACK the instant the frame is known-good, BEFORE executing it.
    #
    # Without this the host cannot tell "the frame never arrived" from "the
    # frame arrived and is queued behind other work", so it retries -- and the
    # retry is the pump: the reply was already coming, and the duplicate only
    # deepens the queue. Measured on hardware as 39 of 49 replies arriving
    # after their waiter had retired.
    #
    # The host treats ACK as "stop retrying, keep waiting" and ignores its
    # absence, so this is additive and needs no coordinated cutover.
    try { $port.WriteLine("ACK|$seq") } catch { }

    # MULTI-CHUNK REQUESTS, for every verb except PUT (which has always done its
    # own reassembly, because its chunk 1 carries the destination path instead
    # of payload).  The host used to send each command as a single frame however
    # long it was, and this wire drops bytes on overrun -- so a long command
    # failed on LENGTH rather than content, which is exactly the "long commands
    # never come back" behaviour.
    #
    # Accumulate the BASE64 and decode once at the end.  Decoding each chunk on
    # arrival would be wrong: a multi-byte UTF-8 character can straddle a chunk
    # boundary, and each piece would decode to mojibake independently.
    #
    # Nothing is sent back for a non-final chunk.  The ACK above already told
    # the host the frame landed, and the host waits for exactly one reply per
    # request.
    if ($verb -ne 'PUT' -and $total -gt 1) {
        if ($idx -eq 1) { $reqData[$seq] = New-Object Text.StringBuilder }
        if (-not $reqData.ContainsKey($seq)) {
            Send-Err $seq "chunk $idx/$total arrived with no chunk 1"
            continue
        }
        [void]$reqData[$seq].Append($b64)
        if ($idx -lt $total) { continue }
        $b64 = $reqData[$seq].ToString()
        $reqData.Remove($seq)
    }

    # Retry identity is based on the complete logical request, not an
    # individual transport chunk.  Therefore a retry of a multi-chunk command
    # is ACKed and accumulated normally, then replayed exactly once after its
    # final chunk arrives.  The command itself is never executed again.
    if ($verb -ne 'PUT') {
        $script:CurrentRequestKey = "$verb|$total|$b64"
        if ($script:ReplyCache.Contains($seq)) {
            $cached = $script:ReplyCache[$seq]
            if ($cached.Key -ne $script:CurrentRequestKey) {
                Send-UncachedErr $seq 'sequence ID reused with different request content'
            } else {
                foreach ($replyLine in $cached.Lines) { Send-Line $replyLine }
            }
            continue
        }
    }

    $arg = ''
    if ($b64.Length -gt 0) {
        try { $arg = From-B64 $b64 } catch { Send-Err $seq 'base64 decode failed'; continue }
    }

    try {
        switch ($verb) {
            'PING' { Send-Reply $seq ("PONG " + (Get-Date -Format o)) }

            'INFO' {
                Send-Reply $seq "VERSION=$AGENT_VERSION PROTOCOL=REQ-RSP-1 REPLAY=$REPLAY_LIMIT CHUNK=$CHUNK BOUNDED=1 UPDATE=1 PUT=2 PATH=$PSCommandPath"
            }

            'RUN' {
                $result = Invoke-BoundedCmd $arg $RUN_TIMEOUT_MS
                Send-Reply $seq ("EXIT=$($result.ExitCode)`n" + $result.Output)
            }

            'PS' {
                $result = Invoke-BoundedPowerShell $arg $PS_TIMEOUT_MS
                Send-Reply $seq $result.Output
            }

            'PSL' {
                $result = Invoke-BoundedPowerShell $arg $PSL_TIMEOUT_MS
                Send-Reply $seq $result.Output
            }

            'UPDATE' {
                # Validate and promote from inside the currently supervised
                # process. PowerShell has already parsed this running script,
                # so replacing its file is safe; the supervisor launches the
                # new contents only after this process exits cleanly.
                if ([string]::IsNullOrWhiteSpace($PSCommandPath)) {
                    throw 'agent update requires a file-backed supervised process'
                }
                $updateFields = $arg -split "`n", 2
                if ($updateFields.Count -ne 2) {
                    throw 'UPDATE requires staged path and SHA-256'
                }
                $candidate = $updateFields[0].Trim()
                $expectedHash = $updateFields[1].Trim().ToLowerInvariant()
                if ($candidate -ne "$PSCommandPath.next") {
                    throw 'replacement agent must use the supervised .next path'
                }
                if ($expectedHash -notmatch '^[0-9a-f]{64}$') {
                    throw 'replacement agent SHA-256 is malformed'
                }
                $previous = "$PSCommandPath.previous"
                try {
                    $tokens = $null
                    $parseErrors = $null
                    [void][Management.Automation.Language.Parser]::ParseFile(
                        $candidate, [ref]$tokens, [ref]$parseErrors
                    )
                    if ($parseErrors.Count -ne 0) {
                        throw ("replacement agent failed syntax validation: " +
                            (($parseErrors | ForEach-Object Message) -join '; '))
                    }
                    $hash = (Get-FileHash -LiteralPath $candidate -Algorithm SHA256).Hash.ToLowerInvariant()
                    if ($hash -ne $expectedHash) {
                        throw "replacement agent SHA-256 mismatch: $hash"
                    }
                    Copy-Item -LiteralPath $PSCommandPath -Destination $previous -Force
                    Move-Item -LiteralPath $candidate -Destination $PSCommandPath -Force
                    Send-Reply $seq "UPDATED SHA256=$hash; supervisor restart follows"
                    try { $port.Close() } catch { }
                    exit 0
                } catch {
                    Remove-Item -LiteralPath $candidate -Force -ErrorAction SilentlyContinue
                    throw
                }
            }

            'GET' {
                if (-not (Test-Path -LiteralPath $arg)) { Send-Err $seq "no such file: $arg"; break }
                $bytes = [IO.File]::ReadAllBytes($arg)
                Send-Reply $seq ([Convert]::ToBase64String($bytes))
            }

            'PUT' {
                # Chunk 1 carries the destination path; the rest carry base64
                # file data. Every index is idempotent. A host may therefore
                # retransmit after a lost ACK/RSP without duplicating bytes.
                if ($putDone.Contains($seq)) {
                    if ($idx -eq $total) { Send-Reply $seq $putDone[$seq] }
                    else { Send-Err $seq 'PUT already completed' }
                    break
                }
                if ($idx -eq 1) {
                    $putPath[$seq] = $arg
                    $putData[$seq] = New-Object Text.StringBuilder
                    $putNext[$seq] = 2
                } else {
                    if (-not $putPath.ContainsKey($seq)) {
                        Send-Err $seq "PUT chunk $idx/$total arrived with no chunk 1"
                        break
                    }
                    $next = [int]$putNext[$seq]
                    if ($idx -lt $next) {
                        Send-Line ("RSP|{0}|{1}|{2}|{3}|{4}" -f $seq, $idx, $total, '', (Get-Crc32 ''))
                        break
                    }
                    if ($idx -ne $next) {
                        Send-Err $seq "PUT expected chunk $next/$total, got $idx/$total"
                        break
                    }
                    [void]$putData[$seq].Append($arg)
                    $putNext[$seq] = $idx + 1
                }
                if ($idx -eq $total) {
                    $dest = $putPath[$seq]
                    $dir = Split-Path -Parent $dest
                    if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
                    [IO.File]::WriteAllBytes($dest, [Convert]::FromBase64String($putData[$seq].ToString()))
                    $len = (Get-Item -LiteralPath $dest).Length
                    $putPath.Remove($seq); $putData.Remove($seq); $putNext.Remove($seq)
                    $completed = "WROTE $dest $len bytes"
                    $putDone.Add($seq, $completed)
                    while ($putDone.Count -gt $PUT_REPLAY_LIMIT) { $putDone.RemoveAt(0) }
                    Send-Reply $seq $completed
                } else {
                    Send-Line ("RSP|{0}|{1}|{2}|{3}|{4}" -f $seq, $idx, $total, '', (Get-Crc32 ''))
                }
            }

            default { Send-Err $seq "unknown verb: $verb" }
        }
    } catch {
        Send-Err $seq ($_.Exception.Message)
    }
    } catch {
        # Last-resort guard: keep listening no matter what went wrong above.
        try { Start-Sleep -Milliseconds 50 } catch { }
    }
}
