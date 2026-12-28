# SPDX-License-Identifier: MIT
param(
    [Parameter(Mandatory=$true)][string]$Path,
    [Parameter(Mandatory=$true)][int]$DwmProcessId,
    [Parameter(Mandatory=$true)][DateTime]$DwmStart,
    [Parameter(Mandatory=$true)][DateTime]$TrialStart,
    [Parameter(Mandatory=$true)][string]$TraceName,
    [DateTime]$Now=[DateTime]::UtcNow,
    [int]$ConsumerProcessId
)
$ErrorActionPreference='Stop'

# The consumer appends JSONL while this check runs. Only complete lines count;
# a partial last line is neither a successful event nor a corrupt old record.
$file=[IO.FileStream]::new($Path,[IO.FileMode]::Open,[IO.FileAccess]::Read,([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
$reader=[IO.StreamReader]::new($file)
try{$text=$reader.ReadToEnd()}finally{$reader.Dispose()}
$end=$text.LastIndexOf("`n")
if($end -lt 0){throw 'No complete UMD trace records'}
$rows=@($text.Substring(0,$end) -split '[\r\n]+' | Where-Object {$_} | ForEach-Object {$_|ConvertFrom-Json})
# The consumer must have been attached before this trial. Check every
# complete state, since a later healthy sample cannot repair a gap.
$start=$rows[0]
$trialTime=$TrialStart.ToUniversalTime().ToFileTimeUtc()
$nowTime=$Now.ToUniversalTime().ToFileTimeUtc()
if($start.event -ne 'TraceStart' -or $start.pid -le 0 -or
    ($ConsumerProcessId -and $start.pid -ne $ConsumerProcessId) -or
    $start.time -le 0 -or $start.time -gt $trialTime){
    throw 'Expected the live consumer at the start of the trace'
}
$stateIndex=-1
$lastTime=$start.time
for($i=0;$i -lt $rows.Count;$i++){
    $row=$rows[$i]
    if($row.event -eq 'TraceEnd' -or ($i -gt 0 -and $row.event -eq 'TraceStart')){
        throw 'UMD live consumer exited or restarted'
    }
    if($i -gt 0 -and $row.event -ne 'TraceState'){continue}
    if($row.session -cne $TraceName -or $row.pid -ne $start.pid -or
        $row.query_status -ne 0 -or $row.process_status -ne 0 -or $row.invalid -ne 0 -or
        $row.time -lt $lastTime -or $row.time -gt $nowTime){
        throw 'UMD consumer identity, clock or decoder status changed'
    }
    foreach($field in 'events_lost','log_buffers_lost','realtime_buffers_lost'){
        if($null -eq $row.$field -or $row.$field -lt 0 -or $row.$field -ne $start.$field){
            throw ('UMD trace loss after attachment in '+$field)
        }
    }
    $lastTime=$row.time
    if($i -gt 0){$stateIndex=$i}
}
if($stateIndex -lt 1 -or $lastTime -lt $trialTime -or $nowTime-$lastTime -gt 100000000){
    throw 'No recent complete UMD buffer for the current trial'
}
$state=$rows[$stateIndex]
$begin=[Math]::Max($trialTime,$DwmStart.ToUniversalTime().ToFileTimeUtc())

# Only the prefix covered by TraceState has published loss counters. Require
# the latest device transition to be a successful creation. A Present alone
# cannot revive a destroyed device or repair a failed creation.
$created=$null
$present=$null
for($i=1;$i -lt $stateIndex;$i++){
    $row=$rows[$i]
    if($row.pid -ne $DwmProcessId -or $row.image -ne 'dwm.exe' -or
        $row.time -lt $begin -or $row.time -gt $state.time){continue}
    if($row.id -in @(10,11,27,28)){
        if(!$created -or $row.time -ge $created.time){$created=$row}
    }elseif($row.id -eq 13){
        if(!$present -or $row.time -ge $present.time){$present=$row}
    }
}
if(!$created -or $created.id -ne 11 -or $created.event -ne 'CreateDeviceResult' -or
    $created.status -ne '00000000' -or !$present -or $present.event -ne 'Present' -or
    $present.status -ne '00000000' -or $present.time -le $created.time){
    throw 'Expected a successful hardware device creation followed by a successful Present from current DWM'
}
# Complete rows after the last state cannot establish success. If they
# contradict the checked prefix, wait for the next validated buffer.
for($i=$stateIndex+1;$i -lt $rows.Count;$i++){
    $row=$rows[$i]
    if($row.pid -eq $DwmProcessId -and $row.image -eq 'dwm.exe' -and $row.time -ge $begin -and
        ($row.id -in @(10,11,27,28) -or ($row.id -eq 13 -and $row.status -ne '00000000'))){
        throw 'DWM device changed or Present failed after the last complete buffer'
    }
}
[pscustomobject]@{CreateDevice=$created;Present=$present;ConsumerStart=$start;ConsumerState=$state}
