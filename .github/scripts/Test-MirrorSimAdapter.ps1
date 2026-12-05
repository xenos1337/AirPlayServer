param(
  [Parameter(Mandatory = $true)]
  [string]$RuntimeDir,
  [string]$ExpectedProtocolVersion = '0.8.0'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$RuntimeDir = [System.IO.Path]::GetFullPath($RuntimeDir)
$adapterPath = Join-Path $RuntimeDir 'MirrorSimAdapter.exe'
if (-not (Test-Path -LiteralPath $adapterPath -PathType Leaf)) {
  throw "Expected runtime output '$adapterPath' was not produced."
}

# Reads one output stream of the adapter to its end on a thread of its own.
# Both streams are read like this for the whole run, so the adapter never
# waits on a full pipe while this script is busy with something else.
function Start-LineReader {
  param([System.IO.StreamReader]$Reader)

  $lines = [System.Collections.Concurrent.BlockingCollection[string]]::new()
  $worker = [powershell]::Create()
  [void]$worker.AddScript({
      param($reader, $lines)
      try {
        while ($null -ne ($line = $reader.ReadLine())) {
          $lines.Add($line)
        }
      }
      finally {
        $lines.CompleteAdding()
      }
    }.ToString()).AddArgument($Reader).AddArgument($lines)
  [void]$worker.BeginInvoke()
  return [pscustomobject]@{ Lines = $lines; Worker = $worker }
}

# Returns the next event the adapter wrote, or $null if none came in time.
function Read-AdapterEvent {
  param([int]$TimeoutMilliseconds)

  $line = $null
  if (-not $adapterOutput.Lines.TryTake([ref]$line, $TimeoutMilliseconds)) {
    return $null
  }
  return $line | ConvertFrom-Json
}

# What the adapter wrote and nobody consumed yet, for a failure message.
function Get-AdapterTrace {
  if ($adapterProcess.HasExited) {
    # The readers are a moment behind a process that has just exited.
    $deadline = [DateTime]::UtcNow.AddSeconds(2)
    while ([DateTime]::UtcNow -lt $deadline -and
      -not ($adapterOutput.Lines.IsAddingCompleted -and $adapterErrors.Lines.IsAddingCompleted)) {
      Start-Sleep -Milliseconds 20
    }
  }
  $newLine = [Environment]::NewLine
  $unreadOutput = $adapterOutput.Lines.ToArray() -join $newLine
  $errorOutput = $adapterErrors.Lines.ToArray() -join $newLine
  return "${newLine}Unread stdout:${newLine}${unreadOutput}${newLine}stderr:${newLine}${errorOutput}"
}

$startInfo = [System.Diagnostics.ProcessStartInfo]::new()
$startInfo.FileName = $adapterPath
$startInfo.WorkingDirectory = $RuntimeDir
$startInfo.UseShellExecute = $false
$startInfo.CreateNoWindow = $true
$startInfo.RedirectStandardInput = $true
$startInfo.RedirectStandardOutput = $true
$startInfo.RedirectStandardError = $true
$startInfo.EnvironmentVariables['MIRRORSIM_EXTERNAL_DNSSD'] = '1'
$startInfo.EnvironmentVariables['MIRRORSIM_HARDWARE_ADDRESS'] = '0210ABCDEF08'

$adapterProcess = [System.Diagnostics.Process]::new()
$adapterProcess.StartInfo = $startInfo
if (-not $adapterProcess.Start()) {
  throw 'MirrorSimAdapter smoke test could not start.'
}

$adapterOutput = $null
$adapterErrors = $null
try {
  $adapterOutput = Start-LineReader -Reader $adapterProcess.StandardOutput
  $adapterErrors = Start-LineReader -Reader $adapterProcess.StandardError

  $ready = Read-AdapterEvent -TimeoutMilliseconds 5000
  if ($null -eq $ready) {
    throw "MirrorSimAdapter did not emit receiver_ready within five seconds. $(Get-AdapterTrace)"
  }
  if ($ready.name -ne 'receiver_ready') {
    throw "MirrorSimAdapter emitted '$($ready.name)' before receiver_ready."
  }
  if ($ready.protocol_version -ne $ExpectedProtocolVersion) {
    throw "Expected adapter protocol $ExpectedProtocolVersion, received '$($ready.protocol_version)'."
  }
  $requiredCapabilities = @(
    'pcm-audio',
    'sender-volume',
    'video-geometry',
    'video-sender-state',
    'external-dnssd'
  )
  foreach ($capability in $requiredCapabilities) {
    if ($ready.capabilities -notcontains $capability) {
      throw "MirrorSimAdapter did not advertise the required $capability capability."
    }
  }

  # A command line that is not complete JSON is answered with an error event:
  # the adapter neither crashes nor acts on the part it could read.
  $adapterProcess.StandardInput.WriteLine('{"name":"start_session","session_id":"runtime-smoke-session","receiver_name":"MirrorSim Runtime Smoke"')
  $adapterProcess.StandardInput.Flush()
  $rejection = Read-AdapterEvent -TimeoutMilliseconds 5000
  if ($null -eq $rejection) {
    throw "MirrorSimAdapter did not answer a malformed command within five seconds. $(Get-AdapterTrace)"
  }
  if ($rejection.name -ne 'receiver_error' -or $rejection.code -ne 'invalid_command') {
    throw "MirrorSimAdapter answered a malformed command with '$($rejection | ConvertTo-Json -Compress)' instead of an invalid_command error."
  }
  if ($adapterProcess.HasExited) {
    throw "MirrorSimAdapter exited with code $($adapterProcess.ExitCode) after a malformed command. $(Get-AdapterTrace)"
  }

  $adapterProcess.StandardInput.WriteLine('{"name":"start_session","session_id":"runtime-smoke-session","expected_stream_id":"runtime-smoke-stream","receiver_name":"MirrorSim Runtime Smoke","trusted_device_ids":[],"blocked_device_ids":[]}')
  $adapterProcess.StandardInput.Flush()

  $listenDeadline = [DateTime]::UtcNow.AddSeconds(8)
  $listeningPorts = @()
  do {
    if ($adapterProcess.HasExited) {
      throw "MirrorSimAdapter exited with code $($adapterProcess.ExitCode) while starting its AirPlay listeners. $(Get-AdapterTrace)"
    }
    $listeningPorts = @(
      Get-NetTCPConnection -State Listen -ErrorAction SilentlyContinue |
        Where-Object { $_.OwningProcess -eq $adapterProcess.Id -and $_.LocalPort -in @(5001, 7001) } |
        Select-Object -ExpandProperty LocalPort -Unique
    )
    if ($listeningPorts.Count -lt 2) {
      Start-Sleep -Milliseconds 100
    }
  } while ($listeningPorts.Count -lt 2 -and [DateTime]::UtcNow -lt $listenDeadline)

  if (5001 -notin $listeningPorts -or 7001 -notin $listeningPorts) {
    throw "MirrorSimAdapter did not listen on both AirPlay ports. Observed: $($listeningPorts -join ', '). $(Get-AdapterTrace)"
  }

  $adapterProcess.StandardInput.WriteLine('{"name":"shutdown"}')
  $adapterProcess.StandardInput.Close()
  if (-not $adapterProcess.WaitForExit(10000)) {
    throw "MirrorSimAdapter did not stop within ten seconds. $(Get-AdapterTrace)"
  }
  if ($adapterProcess.ExitCode -ne 0) {
    throw "MirrorSimAdapter smoke test exited with code $($adapterProcess.ExitCode). $(Get-AdapterTrace)"
  }
}
finally {
  # Nothing in here may throw: it would replace the error that got us here.
  try {
    if (-not $adapterProcess.HasExited) {
      $adapterProcess.Kill()
      [void]$adapterProcess.WaitForExit(5000)
    }
  }
  catch {
    Write-Warning "MirrorSimAdapter could not be stopped: $($_.Exception.Message)"
  }
  try {
    $adapterProcess.Dispose()
    # The readers end with the adapter. One that is still reading is left
    # alone: disposing it would wait for a read that may never return.
    $readerDeadline = [DateTime]::UtcNow.AddSeconds(2)
    foreach ($reader in @($adapterOutput, $adapterErrors)) {
      if ($null -eq $reader) {
        continue
      }
      while ($reader.Worker.InvocationStateInfo.State -eq 'Running' -and [DateTime]::UtcNow -lt $readerDeadline) {
        Start-Sleep -Milliseconds 20
      }
      if ($reader.Worker.InvocationStateInfo.State -ne 'Running') {
        $reader.Worker.Dispose()
      }
    }
  }
  catch {
    Write-Warning "MirrorSimAdapter smoke test could not release its resources: $($_.Exception.Message)"
  }
}

Write-Host "Validated MirrorSimAdapter protocol $ExpectedProtocolVersion and listeners on ports 5001 and 7001."
