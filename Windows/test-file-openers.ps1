# Tests outerctl's content type, opener, and opener query commands against
# outershell-core, served by OuterShellRegistryPipe from a registry of its own.
# Build with -DOUTERSHELL_REGISTRY_TESTS=ON, then pass the build folder.
param([Parameter(Mandatory)][string]$BuildDirectory)
$ErrorActionPreference = 'Stop'

$root = Join-Path ([IO.Path]::GetTempPath()) "file-openers-$([guid]::NewGuid().ToString('N'))"
$testHome = Join-Path $root 'home'
$data = Join-Path $testHome 'data'
New-Item -ItemType Directory -Force -Path $data, (Join-Path $root 'registry') | Out-Null
$pipe = "\\.\pipe\outershell-file-openers-test-$PID"
$server = Start-Process -FilePath (Join-Path $BuildDirectory 'OuterShellRegistryPipe.exe') -PassThru -WindowStyle Hidden `
    -ArgumentList $pipe, (Join-Path $root 'registry\registry.bin')
$savedProfile = $env:USERPROFILE
$env:OUTERSHELLD_API_SOCKET = $pipe
$env:USERPROFILE = $testHome
$outerctlPath = Join-Path $BuildDirectory 'outerctl.exe'
function outerctl { $output = & $outerctlPath @args 2>&1; if ($LASTEXITCODE) { throw "outerctl $args failed: $output" }; ($output -join "`n") }
function expect($name, $actual, $expected) {
    if ($actual -cne $expected) { throw "error: $name`nexpected:`n$expected`nactual:`n$actual" }
}
try {
    for ($i = 0; $i -lt 100 -and -not (Test-Path $pipe); $i++) { Start-Sleep -Milliseconds 50 }
    $dbPipe = '\\.\pipe\outershell-file-openers-test-db'
    $hexPipe = '\\.\pipe\outershell-file-openers-test-hex'
    outerctl backend upsert --backend org.example.db --name 'DB viewer' | Out-Null
    outerctl endpoint upsert --backend org.example.db --socket-path $dbPipe | Out-Null
    outerctl backend upsert --backend org.example.hex --name Hex | Out-Null
    outerctl endpoint upsert --backend org.example.hex --socket-path $hexPipe | Out-Null
    outerctl content-type add --backend org.example.db --content-type org.example.sqlite `
        --name 'SQLite database' --conforms-to public.data --extensions 'sqlite,db' | Out-Null
    outerctl opener upsert --backend org.example.db --content-type org.example.sqlite `
        --url-template '/open?file={file}' --capabilities 'view,edit' | Out-Null
    outerctl opener upsert --backend org.example.hex --content-type public.data `
        --url-template '/?path={file}' --capabilities view | Out-Null
    [IO.File]::WriteAllBytes((Join-Path $data 'inventory.sqlite'), [Text.Encoding]::ASCII.GetBytes("SQLite format 3`0"))

    $header = "content_type`tservice_id`tdisplay_name`tsocket_path`turl`tcapabilities"
    function encoded($path) { [Uri]::EscapeDataString($path) }
    $dbField = $dbPipe.Replace('\', '\\')
    $hexField = $hexPipe.Replace('\', '\\')
    function dbRow($file) { "org.example.sqlite`torg.example.db`tDB viewer`t$dbField`t$dbField/open?file=$file`tview,edit" }
    function hexRow($file) { "public.data`torg.example.hex`tHex`t$hexField`t$hexField/?path=$file`tview" }

    expect 'the content type is listed' (outerctl content-type list --backend org.example.db) `
        "service_id`tidentifier`tdisplay_name`tconforms_to`textensions`tmime_types`norg.example.db`torg.example.sqlite`tSQLite database`tpublic.data`tsqlite,db`t"
    expect 'a built-in content type is listed' ((outerctl content-type list --content-type public.png) -split "`n")[1] `
        "`tpublic.png`tPNG`tpublic.image`tpng`timage/png"
    expect 'the openers are listed' (outerctl opener list) `
        "content_type`tfrontend_id`turl_template`trank`tcapabilities`norg.example.sqlite`torg.example.db:main`t/open?file={file}`t0`tview,edit`npublic.data`torg.example.hex:main`t/?path={file}`t0`tview"

    $inventoryPath = Join-Path $data 'inventory.sqlite'
    $inventory = encoded $inventoryPath
    expect 'a file of a custom type, and the type it conforms to' (outerctl opener query --file $inventoryPath) `
        "$header`n$(dbRow $inventory)`n$(hexRow $inventory)"
    expect '~ is the home folder' (outerctl opener query --file '~\data\inventory.sqlite') (outerctl opener query --file $inventoryPath)
    Push-Location $data
    try {
        [Environment]::CurrentDirectory = $data
        expect 'a relative path is relative to the current folder' (outerctl opener query --file inventory.sqlite) `
            (outerctl opener query --file $inventoryPath)
    } finally { Pop-Location }

    $unknownPath = Join-Path $data 'notes.zzzunknown'
    Set-Content -Path $unknownPath -Value 'notes' -Encoding ASCII
    $unknown = encoded $unknownPath
    expect 'an unknown extension gets only the openers of every file' (outerctl opener query --file $unknownPath) `
        "$header`n$(hexRow $unknown)"
    $missing = encoded (Join-Path $data 'missing.db')
    expect "a file that doesn't exist is known by its name" (outerctl opener query --file (Join-Path $data 'missing.db')) `
        "$header`n$(dbRow $missing)`n$(hexRow $missing)"
    $nothing = encoded (Join-Path $data 'nothing.zzzunknown')
    expect "a file that doesn't exist, of an unknown type, is still data" `
        (outerctl opener query --file (Join-Path $data 'nothing.zzzunknown')) "$header`n$(hexRow $nothing)"
    $accented = Join-Path $data "caf$([char]0xE9).db"
    expect 'a path that is not ASCII' (outerctl opener query --file $accented) `
        "$header`n$(dbRow (encoded $accented))`n$(hexRow (encoded $accented))"
    expect 'a content type alone, with its conformance' (outerctl opener query --content-type org.example.sqlite) `
        "$header`n$(dbRow '')`n$(hexRow '')"
    expect 'an explicit content type decides for a file' `
        (outerctl opener query --file $unknownPath --content-type org.example.sqlite) "$header`n$(dbRow $unknown)`n$(hexRow $unknown)"

    function rejects { $ErrorActionPreference = 'Continue'; & $outerctlPath @args 2>&1 | Out-Null; $LASTEXITCODE -ne 0 }
    if (-not (rejects opener query)) { throw 'error: a query without --file or --content-type was accepted' }
    if (-not (rejects opener query --content-type 'not a type!')) { throw 'error: an invalid content type was accepted' }
    if (-not (rejects opener upsert --backend org.example.missing --content-type public.data)) {
        throw 'error: an opener of a backend that is not registered was accepted'
    }

    outerctl opener remove --backend org.example.hex --content-type public.data | Out-Null
    outerctl content-type remove --backend org.example.db --content-type org.example.sqlite | Out-Null
    expect 'removing them' (outerctl opener query --file $inventoryPath) $header
    outerctl backend remove --backend org.example.db | Out-Null
    expect 'removing a backend removes its openers' (outerctl opener list) "content_type`tfrontend_id`turl_template`trank`tcapabilities"
    'outerctl file opener tests passed'
} finally {
    $env:USERPROFILE = $savedProfile
    Remove-Item Env:OUTERSHELLD_API_SOCKET
    Stop-Process -Id $server.Id -Force -ErrorAction SilentlyContinue
    $server.WaitForExit(5000) | Out-Null
    Remove-Item -Recurse -Force $root -ErrorAction SilentlyContinue
}
