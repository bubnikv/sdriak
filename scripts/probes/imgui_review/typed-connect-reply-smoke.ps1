param([ValidateSet('spyserver', 'rfspace')][string]$Source)
$sourceName = if ($Source -eq 'spyserver') { 'SpyServer' } else { 'RFspace' }
$moduleName = "${Source}_source"
$ErrorActionPreference = 'Stop'
$root = Join-Path $PSScriptRoot ('typed-connect-smoke-' + [guid]::NewGuid().ToString('N'))
$moduleDir = Join-Path $root 'modules'
$bin = Join-Path $PSScriptRoot 'win-build-no-pdb/RelWithDebInfo'
New-Item -ItemType Directory -Path $moduleDir -Force | Out-Null
Copy-Item -LiteralPath (Join-Path $bin "modules/$moduleName.dll") -Destination $moduleDir
@{
    modulesDirectory = $moduleDir
    source = $sourceName
    modules = @()
    moduleInstances = @{ 'Connect pilot' = @{ module = $moduleName; enabled = $true } }
} | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $root 'config.json')

$loopback = [Net.IPAddress]::Loopback
$portPicker = [Net.Sockets.TcpListener]::new($loopback, 0)
$portPicker.Start()
$serverPort = $portPicker.LocalEndpoint.Port
$portPicker.Stop()
$upstream = [Net.Sockets.TcpListener]::new($loopback, 0)
$upstream.Start()
$upstreamPort = $upstream.LocalEndpoint.Port

function Send-Command([int]$command, [byte[]]$payload) {
    $stream.Write([BitConverter]::GetBytes([uint32]0))
    $stream.Write([BitConverter]::GetBytes([uint32](12 + $payload.Length)))
    $stream.Write([BitConverter]::GetBytes([uint32]$command))
    $stream.Write($payload)
}

function Read-Ack([int]$command) {
    for ($i = 0; $i -lt 12; ++$i) {
        $kind = $reader.ReadUInt32()
        $length = $reader.ReadUInt32()
        if ($length -lt 8 -or $length -gt 1000000) { throw "Invalid packet length $length" }
        $packet = $reader.ReadBytes($length - 8)
        if ($packet.Length -ne $length - 8) { throw 'Incomplete response' }
        if ($kind -eq 6) { throw "Server error $($packet[0])" }
        if ($kind -eq 1 -and $packet.Length -ge 4 -and [BitConverter]::ToUInt32($packet, 0) -eq $command) {
            return ,([byte[]]$packet[4..($packet.Length - 1)])
        }
    }
    throw "No ACK for command $command"
}

function Encode-Text([string]$text) {
    $bytes = [Text.Encoding]::UTF8.GetBytes($text)
    return ,([byte[]](@(4) + [BitConverter]::GetBytes([uint16]$bytes.Length) + $bytes))
}

function Set-Control([string]$id, [byte[]]$value, [string]$expectedReason = '') {
    [byte[]]$payload = [BitConverter]::GetBytes([int]0) + (Encode-Text $id) + $value
    Send-Command 10 $payload
    $reply = Read-Ack 10
    if ($reply.Length -lt 3 -or $reply[0] -ne 4) { throw "Missing explicit result for $id" }
    $size = [BitConverter]::ToUInt16($reply, 1)
    if ($reply.Length -lt 3 + $size) { throw "Truncated result for $id" }
    $reason = [Text.Encoding]::UTF8.GetString($reply, 3, $size)
    if ($reason -ne $expectedReason) { throw "Unexpected result for ${id}: '$reason'" }
}

$process = $null
$connection = $null
$iq = $null
try {
    $process = Start-Process -FilePath (Join-Path $bin 'sdriak.exe') -ArgumentList @('--server', '--addr', '127.0.0.1', '--port', $serverPort, '--root', $root) -WindowStyle Hidden -PassThru -RedirectStandardOutput (Join-Path $root 'server.log') -RedirectStandardError (Join-Path $root 'server.err')
    for ($i = 0; $i -lt 40; ++$i) {
        if ($process.HasExited) { throw "SDRIAK exited with code $($process.ExitCode)" }
        $connection = [Net.Sockets.TcpClient]::new()
        try {
            $connection.Connect($loopback, $serverPort)
            break
        }
        catch {
            $connection.Dispose()
            $connection = $null
            Start-Sleep -Milliseconds 100
        }
    }
    if ($null -eq $connection) { throw 'The server did not listen on loopback' }
    $connection.ReceiveTimeout = 5000
    $stream = $connection.GetStream()
    $reader = [IO.BinaryReader]::new($stream)
    $hello = [byte[]]::new(44)
    [BitConverter]::GetBytes([uint32]0x41494453).CopyTo($hello, 0)
    [BitConverter]::GetBytes([uint16]2).CopyTo($hello, 4)
    [Text.Encoding]::ASCII.GetBytes('sdriak').CopyTo($hello, 12)
    Send-Command 8 $hello
    $null = Read-Ack 8
    Send-Command 0 ([byte[]]@())
    $menu = [Text.Encoding]::UTF8.GetString((Read-Ack 0))
    foreach ($id in @("$Source.host", "$Source.port", "$Source.connect")) {
        if (!$menu.Contains($id)) { throw "Missing typed control $id" }
    }
    Set-Control "$Source.host" (Encode-Text '127.0.0.1')
    Set-Control "$Source.port" ([byte[]](@(2) + [BitConverter]::GetBytes([int]0))) 'Port must be between 1 and 65535'
    Set-Control "$Source.port" ([byte[]](@(2) + [BitConverter]::GetBytes([int]$upstreamPort)))
    $accept = $upstream.AcceptTcpClientAsync()
    if ($accept.Wait(200)) { throw 'The receiver connected before Connect' }
    [byte[]]$action = [BitConverter]::GetBytes([int]0) + (Encode-Text "$Source.connect")
    function Read-ConnectResult {
        $reply = Read-Ack 11
        if ($reply.Length -lt 3 -or $reply[0] -ne 4) { throw 'Connect lacked an explicit result' }
        $size = [BitConverter]::ToUInt16($reply, 1)
        if ($reply.Length -lt 3 + $size) { throw 'The Connect result was truncated' }
        return [Text.Encoding]::UTF8.GetString($reply, 3, $size)
    }

    Send-Command 11 $action
    $result = Read-ConnectResult
    if ($result) { throw "Connect was refused: $result" }
    if (!$accept.Wait(5000)) { throw 'Connect did not start a connection to the accepted endpoint' }
    $iq = $accept.Result

    $duplicate = $upstream.AcceptTcpClientAsync()
    Send-Command 11 $action
    $result = Read-ConnectResult
    if ($result -notlike '*connection is already active or pending') { throw "The stale Connect was not explicitly rejected: $result" }
    if ($duplicate.Wait(200)) { $duplicate.Result.Dispose(); throw 'The stale Connect opened a second connection' }
    "The real headless $sourceName module accepted Connect, opened the intended endpoint, and rejected the stale action."
}
catch {
    Get-Content -LiteralPath (Join-Path $root 'server.log') -Tail 30 -ErrorAction SilentlyContinue
    Get-Content -LiteralPath (Join-Path $root 'server.err') -Tail 20 -ErrorAction SilentlyContinue
    throw
}
finally {
    if ($iq) { $iq.Dispose() }
    if ($connection) { $connection.Dispose() }
    $upstream.Stop()
    if ($process -and !$process.HasExited) { Stop-Process -InputObject $process }
}


