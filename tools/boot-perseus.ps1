param(
    [string]$ImagePath = "E:\myios\perseus-unixnu-ios16-mainline-boot.img",
    [int]$TimeoutSeconds = 180,
    [switch]$ResetData,
    [string]$DataImagePath = "E:\myios\perseus-data-only-reset.simg"
)

$ErrorActionPreference = "Continue"

if (-not (Test-Path $ImagePath)) {
    Write-Error "Image not found: $ImagePath"
    exit 1
}
if ($ResetData -and -not (Test-Path $DataImagePath)) {
    Write-Error "Data reset image not found: $DataImagePath"
    exit 1
}

function Wait-FastbootReady {
    param([string]$Serial, [int]$WaitSecs = 30)
    for ($i = 0; $i -lt $WaitSecs; $i++) {
        Start-Sleep -Seconds 1
        $fb = (fastboot devices | Out-String)
        if ($fb -match "(?m)^$([regex]::Escape($Serial))\s+fastboot\b") {
            return $true
        }
    }
    return $false
}

function Invoke-FastbootBoot {
    param([string]$Serial, [string]$BootImg, [bool]$DoReset, [string]$DataImg)
    if ($DoReset) {
        Write-Output "Flashing Data-only reset image: $DataImg"
        & fastboot -s $Serial flash userdata $DataImg
        $rc = $LASTEXITCODE
        Write-Output "flash userdata exit code: $rc"
        if ($rc -ne 0) {
            Write-Error "fastboot flash userdata failed with exit code $rc"
            exit $rc
        }
        Write-Output "Resetting Windows fastboot USB endpoint via pnputil..."
        Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
            Where-Object { $_.InstanceId -match 'VID_18D1&PID_D00D' } |
            ForEach-Object { & pnputil /restart-device $_.InstanceId | Out-Null }
        Start-Sleep -Seconds 2
        if (-not (Wait-FastbootReady -Serial $Serial -WaitSecs 30)) {
            Write-Error "Timed out waiting for fastboot after USB restart."
            exit 1
        }
        Start-Sleep -Seconds 1
    }
    Write-Output "Booting image: $BootImg"
    & fastboot -s $Serial boot $BootImg
    if ($LASTEXITCODE -ne 0) {
        Write-Output "fastboot boot failed ($LASTEXITCODE); retrying after USB restart..."
        Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
            Where-Object { $_.InstanceId -match 'VID_18D1&PID_D00D' } |
            ForEach-Object { & pnputil /restart-device $_.InstanceId | Out-Null }
        Start-Sleep -Seconds 2
        if (-not (Wait-FastbootReady -Serial $Serial -WaitSecs 30)) {
            Write-Error "Timed out waiting for fastboot on retry."
            exit 1
        }
        Start-Sleep -Seconds 1
        & fastboot -s $Serial boot $BootImg
    }
    exit $LASTEXITCODE
}

Write-Output "Target image: $ImagePath (ResetData=$ResetData)"
$deadline = (Get-Date).AddSeconds($TimeoutSeconds)

while ((Get-Date) -lt $deadline) {
    $fb = (fastboot devices | Out-String).Trim()
    if ($fb -match "(?m)^(\S+)\s+fastboot\b") {
        $serial = $matches[1]
        Write-Output "Fastboot detected: $fb"
        Invoke-FastbootBoot -Serial $serial -BootImg $ImagePath -DoReset:$ResetData -DataImg $DataImagePath
    }

    $adbOut = (adb devices | Out-String)
    if ($adbOut -match "(?m)^(\S+)\s+(device|recovery)\s*$") {
        $adbSerial = $matches[1]
        $adbState = $matches[2]
        Write-Output "ADB $adbState detected ($adbSerial), rebooting to bootloader..."
        & adb -s $adbSerial reboot bootloader | Out-Null
        for ($i = 0; $i -lt 30; $i++) {
            Start-Sleep -Seconds 1
            $fb = (fastboot devices | Out-String).Trim()
            if ($fb -match "(?m)^(\S+)\s+fastboot\b") {
                $serial = $matches[1]
                Write-Output "Fastboot detected after reboot: $fb"
                Invoke-FastbootBoot -Serial $serial -BootImg $ImagePath -DoReset:$ResetData -DataImg $DataImagePath
            }
        }
        Write-Error "Timed out waiting for fastboot after adb reboot bootloader."
        exit 1
    }

    Start-Sleep -Seconds 1
}

Write-Error "Timed out after ${TimeoutSeconds}s waiting for ADB or Fastboot device."
exit 1
