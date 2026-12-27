# Install the verified web shell for the current user. No driver, default
# browser, certificate, sound or system-wide settings are changed.
[CmdletBinding()]
param([string]$RuntimeZip = '', [switch]$DownloadRuntime)
$ErrorActionPreference='Stop'
$ProgressPreference='SilentlyContinue'
$root=Join-Path $env:LOCALAPPDATA 'Programs\Switch Chromium'
$runtime=Join-Path $root 'runtime-45.4.1'
$exe=Join-Path $runtime 'electron.exe'
$payload=Join-Path $PSScriptRoot 'browser.zip'
$version='web-browser-164-e'
$dest=Join-Path $root $version
$runtimeSha='5AD2F09093CBA71AD7DC8DDB2EF7261978C9130AA07E492556EFE802F6CA74E9'
$exeSha='4BDFF06279B3DC680157344FCAE9200AC9956D67B30BD3122F465D25FD57C697'
$payloadSha='84E88BA5E4A65159C24BCB7E80736BDC45A2DAD957DFE6FA9D397C52987B9691'
function Test-SwitchDigest([string]$Path,[string]$Expected) {
    if((Get-FileHash -Algorithm SHA256 -LiteralPath $Path).Hash -ne $Expected) {
        throw "SHA256 mismatch for $Path"
    }
}
Test-SwitchDigest $payload $payloadSha
$desk=[Environment]::GetFolderPath('Desktop')
$link=Join-Path $desk 'Switch Chromium.lnk'
$w=New-Object -ComObject WScript.Shell
if(Test-Path -LiteralPath $link) {
    $old=$w.CreateShortcut($link)
    if($old.TargetPath -ne $exe -or !(($old.Arguments.Trim('"')) -like "$root\web-browser-*")){
        throw "An unrelated desktop shortcut already exists: $link"
    }
}
[void][IO.Directory]::CreateDirectory($root)
$temp=Join-Path $root ([guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($temp)
try {
    if(!(Test-Path -LiteralPath $runtime)){
        if(!$RuntimeZip -and $DownloadRuntime){
            $RuntimeZip=Join-Path $temp 'electron.zip'
            Invoke-WebRequest -UseBasicParsing -Uri 'https://github.com/electron/electron/releases/download/v45.4.1/electron-v45.4.1-win32-arm64.zip' -OutFile $RuntimeZip
        }
        if(!$RuntimeZip){throw 'Supply -RuntimeZip with the Electron 45.4.1 ARM64 archive or pass -DownloadRuntime.'}
        Test-SwitchDigest $RuntimeZip $runtimeSha
        $folder=Join-Path $temp 'runtime'
        Expand-Archive -LiteralPath $RuntimeZip -DestinationPath $folder
        Test-SwitchDigest (Join-Path $folder 'electron.exe') $exeSha
        [IO.Directory]::Move($folder,$runtime)
    }
    Test-SwitchDigest $exe $exeSha
    $unpacked=Join-Path $temp 'app'
    Expand-Archive -LiteralPath $payload -DestinationPath $unpacked
    $files=@(Get-ChildItem -LiteralPath $unpacked -Force -File)
    if($files.Count -ne 14){throw 'Unexpected payload layout'}
    if(!(Test-Path -LiteralPath $dest)){[IO.Directory]::Move($unpacked,$dest)}
    elseif(@(Get-ChildItem -LiteralPath $dest -Force).Count -ne $files.Count){throw 'Destination changed'}
    else{
        foreach($file in $files){
            Test-SwitchDigest (Join-Path $dest $file.Name) (Get-FileHash -LiteralPath $file.FullName).Hash
        }
    }
    $shortcut=$w.CreateShortcut($link)
    $shortcut.TargetPath=$exe
    $shortcut.Arguments='"'+$dest+'"'
    $shortcut.WorkingDirectory=$dest
    $shortcut.IconLocation="$dest\mark.ico,0"
    $shortcut.Description='Switch Chromium - web browser with Tegra H.264 decoding'
    $shortcut.Save()
    $verified=$w.CreateShortcut($link)
    if($verified.TargetPath -ne $exe -or $verified.Arguments -ne ('"'+$dest+'"')){throw 'Shortcut readback failed'}
    Write-Output "Installed $link. Exit and reopen Switch Chromium to use this build."
} finally {
    if(Test-Path -LiteralPath $temp){Remove-Item -LiteralPath $temp -Force -Recurse}
}
