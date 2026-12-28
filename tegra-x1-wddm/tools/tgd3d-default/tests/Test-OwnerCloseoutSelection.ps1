# SPDX-License-Identifier: MIT
$ErrorActionPreference='Stop'
. (Join-Path $PSScriptRoot '../Baseline-Promotion.ps1')
$d=Join-Path $PSScriptRoot '../../../docs/owner-baseline-20261204'
$path=Join-Path $d 'qualification.json'
$e=Read-SwitchEvidence $path
$ledger=Read-SwitchPolicyJson (Join-Path $d 'selection-faults.json')
$previous=Read-SwitchPolicyJson (Join-Path $d 'previous-repository-baseline.json')
function Clone($x){$x|ConvertTo-Json -Depth 50|ConvertFrom-Json}
function MustBlock([scriptblock]$action){$blocked=$false;try{& $action}catch{$blocked=$true};if(!$blocked){throw 'Changed closeout selection passed'}}
Assert-SwitchPromotion $ledger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path
Assert-SwitchChangedComponentLoads $previous.components $e.Data.components $e.Data
$device=Read-SwitchPolicyJson (Join-Path $d 'previous-device-baseline.json')
Assert-SwitchPromotion $ledger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $device '' $path
$bad=Clone $e.Data;$bad.trial.gpu_code=43
MustBlock {Assert-SwitchPromotion $ledger $bad $e.Sha256 $bad.components $bad.directory $previous '' $path}
$bad=Clone $e.Data;$bad.acceptance.selection_scope='automatic'
MustBlock {Assert-SwitchPromotion $ledger $bad $e.Sha256 $bad.components $bad.directory $previous '' $path}
$bad=Clone $e.Data.components;$bad.'private-x86/TegraGpuD3DVk.dll'='f'*64
MustBlock {Assert-SwitchPromotion $ledger $e.Data $e.Sha256 $bad $e.Data.directory $previous '' $path}
MustBlock {Assert-SwitchPromotion $ledger $e.Data ('f'*64) $e.Data.components $e.Data.directory $previous '' $path}
$changed=Clone $ledger;$new=Clone $ledger.faults[0];$new.id='TEST-NEW-CLOSEOUT-FAULT';$new.status='open';$new.resolution=$null;$changed.faults+=@($new)
MustBlock {Assert-SwitchPromotion $changed $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path}
$missing=Clone $ledger;$missing.faults=@($missing.faults|Select-Object -Skip 1)
MustBlock {Assert-SwitchPromotion $missing $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path}
'PASS exact owner closeout; changed qualification, code, components, scope and fault history rejected'

# These desktop selections retain the previous accepted profile and the open incident.
$docs=Join-Path $PSScriptRoot '../../../docs'
$profiles=@(Get-ChildItem -LiteralPath $docs -Directory -Filter 'owner-baseline-165-*-20??????' |
    Where-Object { $_.Name -cmatch '^owner-baseline-165-[0-9a-f]{8}-20[0-9]{6}$' } |
    Sort-Object Name | ForEach-Object { $_.Name.Substring('owner-baseline-'.Length) })
foreach ($required in '165-6d35815e-20261227','165-bec0efe0-20261227','165-cfdde169-20261229') {
    if ($required -cnotin $profiles) { throw "Missing desktop evidence for $required" }
}
foreach ($folderName in (@('162-20261227','163-20261227','164-20261227','165-20261227') + $profiles)) {
    $profileId=$folderName -replace '-20[0-9]{6}$',''
    $version=$profileId.Split('-')[0]
    $d=Join-Path $docs "owner-baseline-$folderName"
    $path=Join-Path $d 'qualification.json'
    $e=Read-SwitchEvidence $path
    $ledger=Read-SwitchPolicyJson (Join-Path $d 'selection-faults.json')
    foreach($kind in 'repository','device'){
        $previous=Read-SwitchPolicyJson (Join-Path $d ('previous-'+$kind+'-baseline.json'))
        Assert-SwitchPromotion $ledger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path
        Assert-SwitchChangedComponentLoads $previous.components $e.Data.components $e.Data
    }
    $missing=Clone $ledger
    $missing.faults=@($missing.faults|Where-Object id -cne 'GM20B-162-WIDGETS-DPC-159857')
    MustBlock {Assert-SwitchPromotion $missing $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path}
    $changed=Clone $e.Data
    $changed.trial.boot_record=159857
    MustBlock {Assert-SwitchPromotion $ledger $changed $e.Sha256 $changed.components $changed.directory $previous '' $path}
    $changed=Clone $e.Data
    $changed.acceptance.selection_scope='owner-confirmed-closeout'
    MustBlock {Assert-SwitchPromotion $ledger $changed $e.Sha256 $changed.components $changed.directory $previous '' $path}
    $copy=Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid().ToString('N'))
    try {
        $null=New-Item -ItemType Directory -Path $copy -ErrorAction Stop
        Copy-Item (Join-Path $d '*.json') $copy
        $other=Join-Path $copy 'qualification.json'
        Assert-SwitchPromotion $ledger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $other
        [IO.File]::AppendAllText((Join-Path $copy 'incident-159857.json'),' ')
        MustBlock {Assert-SwitchPromotion $ledger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $other}
    } finally {
        if(Test-Path -LiteralPath $copy){Remove-Item -LiteralPath $copy -Recurse -Force}
    }
    $receipt=Read-SwitchPolicyJson (Join-Path $d 'accepted-device-baseline.json')
    $readback=Read-SwitchPolicyJson (Join-Path $d 'permanent-readback.json')
    $approval=Read-SwitchPolicyJson (Join-Path $d 'permanent-grant.json')
    if ($profileId -like '165-*') {
        # Revision-specific profiles record the deployment and grant as JSON lines.
        $deviceHash=(Get-FileHash -LiteralPath (Join-Path $d 'accepted-device-baseline.json')).Hash
        if ($approval.receipt -ine $deviceHash -or
            $approval.previous_receipt -cne $e.Data.predecessor_device_sha256 -or
            !$readback.all_receipts_match -or !$readback.old_profile_matches -or
            $readback.ledger_sha256 -ine (Get-FileHash -LiteralPath (Join-Path $d 'selection-faults.json')).Hash) {
            throw "Desktop receipt chain differs for $profileId"
        }
        $approval=[pscustomobject]@{
            deployment=($approval.output[1] | ConvertFrom-Json)
            grant=($approval.output[2] | ConvertFrom-Json)
        }
        foreach ($name in 'dwm','explorer') {
            $processes=@($readback.modules | Where-Object name -ceq $name)
            if ($processes.Count -ne 1 -or !$processes[0].responding) {
                throw "Missing desktop process $name for $profileId"
            }
            foreach ($dll in 'TegraGpuD3DVk.dll','libvulkan_nouveau.dll','tg_nvk_arm64.dll') {
                $loaded=@($processes[0].modules | Where-Object {
                    $_.path -ieq ($receipt.directory+'\app\'+$dll) -and
                    $_.name -ieq $dll -and $_.sha256 -ceq $receipt.components.$dll
                })
                if ($loaded.Count -ne 1) {throw "Unexpected $name module $dll for $profileId"}
            }
        }
    }
    if ($receipt.qualification_sha256 -cne $e.Sha256 -or
        $receipt.source_commit -cne $e.Data.source_commit -or
        $receipt.directory -cne $e.Data.directory -or
        $receipt.boot_record -ne $e.Data.trial.boot_record -or
        $readback.start_boot -ne $receipt.boot_record -or $readback.end_boot -ne $receipt.boot_record -or
        $readback.version -cne "0.1.0.$version" -or $readback.code -ne 0 -or $readback.driver -cne 'Running' -or
        $readback.permanent -ne $true -or $readback.pending -ne $false -or $readback.once -ne $false -or
        $readback.token -ne $false -or $approval.grant.PersistentNativeBoot -ne $true -or
        $approval.grant.OneUsePermit -ne $false -or $approval.grant.Directory -cne $receipt.directory -or
        $readback.policy -cne $approval.deployment.revision -or
        $readback.grant.ApprovalPolicy -cne $readback.policy -or
        $readback.grant.ApprovedImages -cne $approval.grant.Images -or
        !(Test-SwitchSameProfile $previous.components $readback.recovery.components)) {
        throw "Permanent selection or rollback receipt differs for .$profileId"
    }
    foreach ($profile in $readback.package, $receipt.components, $readback.accepted.components) {
        if (!(Test-SwitchSameProfile $e.Data.components $profile)) {
            throw "Permanent component identity differs for .$profileId"
        }
    }
    "PASS .$profileId desktop, evidence, permanent selection, rollback and retained Widgets fault"
}
