# Release-only checks. Coverage is for product lines linked into the native unit suite.
[CmdletBinding()]
param(
    [string]$BuildDirectory = 'native/build/win-x64',
    [string]$OutputDirectory = 'test-results'
)
$ErrorActionPreference = 'Stop'
$tests = (Resolve-Path (Join-Path $BuildDirectory 'tests')).Path
$null = New-Item -ItemType Directory -Force -Path $OutputDirectory
$report = Join-Path (Resolve-Path $OutputDirectory).Path 'native-coverage.xml'
$summary = Join-Path (Resolve-Path $OutputDirectory).Path 'native-quality.md'

$timing = & (Join-Path $tests 'atrium_search_benchmark.exe')
$benchmarkExit = $LASTEXITCODE
$timing | Tee-Object -FilePath $summary
if ($benchmarkExit) { throw 'Catalog search returned unexpected results or exceeded 2 ms/query.' }

$index = & (Join-Path $tests 'atrium_index_bench.exe') --check-synthetic
$indexExit = $LASTEXITCODE
$index | Where-Object { $_ -match '^(Synthetic index|Query):' } | Tee-Object -FilePath $summary -Append
if ($indexExit) { throw 'Synthetic index exceeded 56 bytes/record or 75 ms/query, or the fixture was incomplete.' }

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$collector = & $vswhere -latest -products '*' -find 'Common7\IDE\Extensions\Microsoft\CodeCoverage.Console\Microsoft.CodeCoverage.Console.exe' |
    Select-Object -First 1
if (!$collector) { throw 'Visual Studio native code coverage tools are required.' }
$unit = Join-Path $tests 'atrium_unit_tests.exe'
& $collector collect -f cobertura -o $report --include-files $unit $unit --gtest_brief=1
if ($LASTEXITCODE) { throw "Native coverage collection failed (exit $LASTEXITCODE)." }

# Cobertura also reports test bodies, STL code and duplicate template instantiations.
# Count each executable source location once, hit if any instance ran.
[xml]$xml = Get-Content -LiteralPath $report -Raw
$lines = @{}
foreach ($class in $xml.SelectNodes('//class')) {
    $file = $class.filename.Replace('\', '/')
    if ($file -notmatch '/native/(core|indexer)/') { continue }
    foreach ($line in $class.SelectNodes('lines/line')) {
        $key = "$file#$($line.number)"
        $lines[$key] = $lines[$key] -or [int]$line.hits -gt 0
    }
}
if (!$lines.Count) { throw 'No native product lines found in Cobertura output.' }
$hits = @($lines.Values | Where-Object { $_ }).Count
$rate = 100.0 * $hits / $lines.Count
$message = 'Native unit coverage (linked product lines): {0:N2}% ({1}/{2}).' -f $rate, $hits, $lines.Count
$message | Tee-Object -FilePath $summary -Append
if ($env:GITHUB_STEP_SUMMARY) { Get-Content $summary | Add-Content $env:GITHUB_STEP_SUMMARY }
# Initial Release measurement: 61% of ~19k linked product lines.
if ($rate -lt 58 -or $hits -lt 10500) { throw 'Native coverage fell below 58% or 10,500 covered lines.' }
