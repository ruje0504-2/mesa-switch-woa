# SPDX-License-Identifier: MIT
# Synthetic host files and registration values; no registry or GPU access.
$ErrorActionPreference='Stop'
. (Join-Path $PSScriptRoot '../Baseline-Promotion.ps1')
. (Join-Path $PSScriptRoot '../Baseline-Device.ps1')
$checks=0
function Check([bool]$Value,[string]$What) {
    if(!$Value){throw $What};$script:checks++
}
function Reject([scriptblock]$Action,[string]$Expected) {
    $rejected=$false
    try{& $Action}catch{if(!$_.Exception.Message.Contains($Expected)){throw};$rejected=$true}
    Check $rejected ('Expected rejection: '+$Expected)
}
function Clone($Value){$Value|ConvertTo-Json -Depth 10|ConvertFrom-Json}
$fixture=Join-Path ([IO.Path]::GetTempPath()) ('switch-private-x86-'+[guid]::NewGuid().ToString('N'))
try {
    [void][IO.Directory]::CreateDirectory((Join-Path $fixture 'app'))
    [void][IO.Directory]::CreateDirectory((Join-Path $fixture 'private-x86'))
    $native=Join-Path (Join-Path $fixture 'app') 'TegraGpuD3DVk.dll'
    $umd=Join-Path (Join-Path $fixture 'private-x86') 'TegraGpuD3DVk.dll'
    $icd=Join-Path (Join-Path $fixture 'private-x86') 'libvulkan_nouveau.dll'
    [IO.File]::WriteAllText($native,'synthetic native/EC implementation')
    [IO.File]::WriteAllText($umd,'synthetic x86 implementation')
    [IO.File]::WriteAllText($icd,'synthetic x86 ICD')
    $names=@('private-x86/TegraGpuD3DVk.dll','private-x86/libvulkan_nouveau.dll')
    $live=Get-SwitchInstalledProfile $fixture (@('TegraGpuD3DVk.dll')+$names)
    Check ($live.'TegraGpuD3DVk.dll' -ne $live.PSObject.Properties[$names[0]].Value) 'Private UMD must not resolve to the native basename'
    Check ($live.PSObject.Properties[$names[0]].Value -eq (Get-FileHash $umd).Hash.ToLowerInvariant()) 'Actual private UMD hash'
    Check ($live.PSObject.Properties[$names[1]].Value -eq (Get-FileHash $icd).Hash.ToLowerInvariant()) 'Actual private ICD hash'
    $base=[pscustomobject]@{'tegragpurender.sys'=('a'*64);'TegraGpuD3DVk.dll'=$live.'TegraGpuD3DVk.dll';
        'libvulkan_nouveau.dll'=('b'*64);'tg_d3d_arm64.dll'=('c'*64);'tg_d3d_x64.dll'=('d'*64);
        'tg_nvk_arm64.dll'=('e'*64);'tg_nvk_x64.dll'=('f'*64);'nv_acr_ucode_prod.bin'=('1'*64)}
    Assert-SwitchProfile $base;Check (Test-SwitchSameProfile $base (Clone $base)) 'Legacy profile remains valid'
    $candidate=Clone $base
    foreach($name in $names){$candidate|Add-Member -NotePropertyName $name -NotePropertyValue $live.PSObject.Properties[$name].Value}
    Assert-SwitchProfile $candidate;Check (Test-SwitchSameProfile $candidate (Clone $candidate)) 'Extended profile roundtrip'
    $partial=Clone $candidate;$partial.PSObject.Properties.Remove($names[1])
    Reject {Assert-SwitchProfile $partial} 'tracked together'
    foreach($bad in @('private-x86/../app/TegraGpuD3DVk.dll','private-x86/other.dll','other/TegraGpuD3DVk.dll','private-x86\TegraGpuD3DVk.dll')){
        Reject {Get-SwitchInstalledProfile $fixture @($bad)} 'Invalid component name'
        $wrong=Clone $base;$wrong|Add-Member -NotePropertyName $bad -NotePropertyValue ('0'*64)
        Reject {Assert-SwitchProfile $wrong} 'Unexpected graphics component name'
    }
    [IO.File]::WriteAllText($umd,'changed private bytes')
    $changed=Clone $candidate;$changed.PSObject.Properties[$names[0]].Value=(Get-SwitchInstalledProfile $fixture @($names[0])).PSObject.Properties[$names[0]].Value
    Check (!(Test-SwitchSameProfile $candidate $changed)) 'Private byte replacement invalidates the accepted identity'
    $slots=@($native,$native,$native,'unchanged-compatibility-stub.dll')
    Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true @($umd) 'MultiString';$checks++
    Assert-SwitchPrivateX86Registration $fixture $base @('legacy-stub',$native,$native,'legacy-stub') $false @() '';$checks++
    $wrongSlots=@('old-native-d3d9.dll',$native,$native,'unchanged-compatibility-stub.dll')
    Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $wrongSlots $true @($umd) 'MultiString'} 'registration differs'
    Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $slots $false @() ''} 'registration differs'
    Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true @($native) 'MultiString'} 'registration differs'
    Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true @($umd) 'String'} 'registration differs'
    $pair=[pscustomobject]@{}
    foreach($name in $names){$pair|Add-Member -NotePropertyName $name -NotePropertyValue $candidate.PSObject.Properties[$name].Value}
    $selection=[pscustomobject]@{directory=$fixture;components=$pair}
    $policyRoot=Join-Path $fixture 'policy'
    function Bind-WowPolicy($value) {
        $json=@{schema=1;files=@{};wow_d3d11=$value}|ConvertTo-Json -Depth 8
        $path=Join-Path $fixture 'bundle.json'
        [IO.File]::WriteAllText($path,$json)
        $revision=(Get-FileHash -LiteralPath $path).Hash.ToLowerInvariant()
        $dst=Join-Path (Join-Path $policyRoot 'policies') $revision
        $null=[IO.Directory]::CreateDirectory($dst)
        [IO.File]::Copy($path,(Join-Path $dst 'manifest.json'))
        [IO.File]::WriteAllText((Join-Path $policyRoot 'active-policy.txt'),$revision)
        Get-SwitchPolicySnapshot $policyRoot
    }
    Reject {Bind-WowPolicy $null} 'Invalid private x86'
    Reject {Bind-WowPolicy 'true'} 'Invalid private x86'
    $bad=Clone $selection;$bad.components.PSObject.Properties.Remove($names[0])
    Reject {Bind-WowPolicy $bad} 'Invalid private x86'
    $bad=Clone $selection;$bad.components.PSObject.Properties[$names[0]].Value='A'*64
    Reject {Bind-WowPolicy $bad} 'Invalid private x86'
    $bad=Clone $selection;$bad.directory='relative'
    Reject {Bind-WowPolicy $bad} 'Invalid private x86'
    Check ($null -eq (Get-SwitchWowSelection ([pscustomobject]@{}))) 'Legacy policy'
    $snap=Bind-WowPolicy $selection
    $selection=$snap.WowD3D11
    [IO.File]::AppendAllText((Join-Path $snap.Directory 'manifest.json'),' ')
    Reject {Get-SwitchPolicySnapshot $policyRoot} 'manifest changed'
    $triple=@(Get-SwitchPrivateX86DriverNames $fixture $candidate $selection)
    Check ($triple.Count -eq 3 -and ($triple -join '|') -ceq (@($umd,$umd,$umd) -join '|')) 'DX9, DX10 and DX11 use the same WOW driver'
    $alternate=Clone $selection;$alternate.directory=$fixture.Replace('\','/')+'/'
    Check (@(Get-SwitchPrivateX86DriverNames $fixture $candidate $alternate).Count -eq 3) 'Trailing slash preserves registration'
    Check (Test-SwitchWowSelection ($fixture.Replace('/','\')+'\') $selection) 'Backslash preserves registration'
    Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true $triple 'MultiString' $selection;$checks++
    Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true $triple 'MultiString'} 'registration differs'
    foreach($wrong in @(@($umd),@($umd,$umd),@($umd,$umd,$umd,$umd),@($umd,$native,$umd),@($umd,$umd,''),@($icd,$umd,$umd))){
        Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true $wrong 'MultiString' $selection} 'registration differs'
    }
    Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true $triple 'String' $selection} 'registration differs'
    Reject {Get-SwitchPrivateX86DriverNames $fixture $changed $selection} 'both selected DLLs'
    Reject {Get-SwitchPrivateX86DriverNames $fixture $partial $selection} 'both selected DLLs'
    Reject {Get-SwitchPrivateX86DriverNames $fixture $base $selection} 'both selected DLLs'
    $other=Clone $selection;$other.directory+='-other'
    Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true @($umd) 'MultiString' $other;$checks++
    Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true $triple 'MultiString' $other} 'registration differs'
    $other=Clone $selection;$other.components.PSObject.Properties.Remove($names[1])
    Reject {Get-SwitchPrivateX86DriverNames $fixture $candidate $other} 'both selected DLLs'
    $other=Clone $selection;$other.components.PSObject.Properties[$names[0]].Value='bad'
    Reject {Get-SwitchPrivateX86DriverNames $fixture $candidate $other} 'both selected DLLs'
    $loaded=[pscustomobject]@{};foreach($name in $names){$loaded|Add-Member -NotePropertyName $name -NotePropertyValue $candidate.PSObject.Properties[$name].Value}
    $case=[pscustomobject]@{client_abi='x86';passed=$true;before_boot=44;after_boot=44;output_verified=$true;normal_exit=$true;loaded_components=$loaded}
    $e=[pscustomobject]@{directory=$fixture;trial=[pscustomobject]@{boot_record=44};cases=@($case)}
    $old=[pscustomobject]@{schema=1;directory=$fixture;source_commit=('a'*40);components=$candidate;qualification='old.json'}
    $new=Clone $old;$new|Add-Member -NotePropertyName wow_d3d11 -NotePropertyValue $true
    Check (!(Test-SwitchWowD3D11 $old) -and (Test-SwitchWowD3D11 $new)) 'Same bytes, different registration'
    Reject {Test-SwitchWowD3D11 ([pscustomobject]@{wow_d3d11='false'})} 'Invalid WOW'
    Save-SwitchRollbackProfile $policyRoot $old
    Save-SwitchRollbackProfile $policyRoot $new
    $legacy=Read-SwitchPolicyJson (Get-SwitchRollbackPath $policyRoot $fixture)
    $modern=Read-SwitchPolicyJson (Get-SwitchRollbackPath $policyRoot $fixture $true)
    Check (!(Test-SwitchWowD3D11 $legacy) -and (Test-SwitchWowD3D11 $modern)) 'Independent recovery receipts'
    Assert-SwitchWowTrial $old $e $candidate $false;$checks++
    Reject {Assert-SwitchWowTrial $new $e $candidate $true} 'registration differs'
    $proof=Clone $e;$proof.trial|Add-Member -NotePropertyName wow_d3d11 -NotePropertyValue $true
    Reject {Assert-SwitchWowTrial $old $proof $candidate $true} 'registration differs'
    Reject {Assert-SwitchWowTrial $new $proof $candidate $false} 'registration differs'
    Reject {Assert-SwitchWowTrial $new $proof $candidate $true} 'Missing x86 D3D11'
    $proof.cases[0]|Add-Member -NotePropertyName graphics_api -NotePropertyValue 'D3D11'
    Assert-SwitchWowTrial $new $proof $candidate $true;$checks++
    foreach($name in $names){
        $bad=Clone $proof;$bad.cases[0].loaded_components.PSObject.Properties.Remove($name)
        Reject {Assert-SwitchWowTrial $new $bad $candidate $true} 'Missing x86 D3D11'
    }
    foreach($field in @('passed','output_verified','normal_exit','client_abi','after_boot','graphics_api')){
        $bad=Clone $proof;$bad.cases[0].$field=$false
        Reject {Assert-SwitchWowTrial $new $bad $candidate $true} 'Missing x86 D3D11'
    }
    Assert-SwitchChangedComponentLoads $base $candidate $e;$checks++
    foreach($field in @('client_abi','normal_exit','output_verified','after_boot')){
        $bad=Clone $e
        $bad.cases[0].$field=switch($field){'client_abi'{'x64'};'after_boot'{45};default{$false}}
        Reject {Assert-SwitchChangedComponentLoads $base $candidate $bad} 'No test on the candidate boot'
    }
    $bad=Clone $e;$bad.cases[0].loaded_components.PSObject.Properties[$names[1]].Value='0'*64
    Reject {Assert-SwitchChangedComponentLoads $base $candidate $bad} 'No test on the candidate boot'
    Reject {Assert-SwitchChangedComponentLoads $candidate $base $e} 'retain the tracked private x86'
    'PASS: '+$checks+' private-x86 identity, registration and actual-client qualification checks; host-only synthetic controls'
} finally {
    if([IO.Directory]::Exists($fixture)){Remove-Item -LiteralPath $fixture -Recurse -Force}
}
