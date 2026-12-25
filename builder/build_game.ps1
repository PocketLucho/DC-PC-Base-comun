# @GAME_TITLE@ : builder
# Generates the recompiled game code from YOUR ROM and compiles it into <id>_game.dll (one per game
# of this program whose ROM is in 'roms': @GAME_ID@_game.dll for a single game).
# Genera el código recompilado del juego a partir de TU ROM y lo compila en <id>_game.dll (uno por
# cada juego de este programa cuya ROM esté en 'roms').
#
# Nothing derived from the game is distributed: this runs on your PC with your own files.
# No se distribuye nada derivado del juego: todo se hace en tu PC con tus propios archivos.

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$builder = $PSScriptRoot
$root = Split-Path -Parent $builder
$exe = Join-Path $root '@GAME_EXE@.exe'
$toolsDir = Join-Path $builder 'tools'
$tcName = 'llvm-mingw-20251104-ucrt-x86_64'
$tcUrl = "https://github.com/mstorsjo/llvm-mingw/releases/download/20251104/$tcName.zip"
$tcSha256 = '171b298f46fa4b5653dc7b01cc5e709caca645991be8e1b0724466c4a282a1ac'
$genDir = Join-Path $builder 'gen'
$objDir = Join-Path $builder 'obj'

function Say($es, $en) { Write-Host ""; Write-Host "== $es" -ForegroundColor Cyan; Write-Host "   $en" -ForegroundColor DarkCyan }
function Fail($es, $en) { Write-Host ""; Write-Host "ERROR: $es" -ForegroundColor Red; Write-Host "       $en" -ForegroundColor Red; exit 1 }

Say '@GAME_TITLE@: construcción del código del juego' '@GAME_TITLE@: building the game code'

# 1. ROMs: the games of this program whose ROM is there (id:romzip[,romzip2...], or id:folder/ for a
#    Dreamcast disc, .chd / .gdi)
function Have-Rom($list) {
	foreach ($z in ($list -split ',')) {
		if ($z.EndsWith('/')) {
			foreach ($d in @((Join-Path $root $z.TrimEnd('/')), (Join-Path $root 'roms'), $root)) {
				if ((Test-Path $d) -and @(Get-ChildItem -LiteralPath $d -File | Where-Object { $_.Extension -in '.chd', '.gdi' }).Count -gt 0) { return $true }
			}
		}
		elseif ((Test-Path (Join-Path $root "roms\$z")) -or (Test-Path (Join-Path $root $z))) { return $true }
	}
	return $false
}
$titles = @('@GAME_TITLES@' -split ' ' | Where-Object { $_ } | ForEach-Object { $p = $_ -split ':'; [pscustomobject]@{ Id = $p[0]; Zip = $p[1] } })
$todo = @($titles | Where-Object { Have-Rom $_.Zip })
foreach ($t in $titles) { if ($todo -notcontains $t) { Write-Host "   (no está $($t.Zip): $($t.Id) no se construye / $($t.Zip) is not there: $($t.Id) is skipped)" -ForegroundColor DarkGray } }
if ($todo.Count -eq 0) {
	Fail "No se encuentra roms\@GAME_ROM_ZIP@. Copia tu romset en la carpeta 'roms'." "roms\@GAME_ROM_ZIP@ not found. Copy your romset to the 'roms' folder."
}
if (-not (Test-Path $exe)) { Fail "No se encuentra $exe" "$exe not found" }

# 2. Compiler (llvm-mingw, free, ~180 MB, only once). Kept in a short folder shared by every game of
#    the base (%LOCALAPPDATA%\NaomiRecomp\tools): its files have long paths, and unpacking it inside a
#    deep folder failed on Windows (MAX_PATH). An older copy next to the builder is still used.
$tcBin = Join-Path $toolsDir "$tcName\bin"
if (-not (Test-Path (Join-Path $tcBin 'x86_64-w64-mingw32-clang++.exe'))) {
	$shared = if ($env:LOCALAPPDATA) { Join-Path $env:LOCALAPPDATA 'NaomiRecomp\tools' } else { $toolsDir }
	$toolsDir = $shared
	$tcBin = Join-Path $toolsDir "$tcName\bin"
}
if (-not (Test-Path (Join-Path $tcBin 'x86_64-w64-mingw32-clang++.exe'))) {
	Say "Descargando el compilador llvm-mingw (180 MB, sólo la primera vez)..." "Downloading the llvm-mingw compiler (180 MB, first time only)..."
	New-Item -ItemType Directory -Force -Path $toolsDir | Out-Null
	$zip = Join-Path $toolsDir "$tcName.zip"
	try { Invoke-WebRequest -Uri $tcUrl -OutFile $zip -UseBasicParsing }
	catch { Fail "No se pudo descargar el compilador: $($_.Exception.Message)" "The compiler could not be downloaded: $($_.Exception.Message)" }
	$hash = (Get-FileHash -Algorithm SHA256 $zip).Hash.ToLower()
	if ($hash -ne $tcSha256) { Remove-Item $zip; Fail "El archivo descargado no es correcto (SHA-256)." "Downloaded file is corrupt (SHA-256 mismatch)." }
	Say "Descomprimiendo en $toolsDir ..." "Extracting to $toolsDir ..."
	$tcDir = Join-Path $toolsDir $tcName
	$tar = Get-Command tar.exe -ErrorAction SilentlyContinue
	if ($tar) { try { & tar.exe -xf $zip -C $toolsDir } catch { } }
	if (-not (Test-Path (Join-Path $tcBin 'x86_64-w64-mingw32-clang++.exe'))) {	# no tar, or it failed: PowerShell
		if (Test-Path $tcDir) { Remove-Item -Recurse -Force $tcDir }
		try { Expand-Archive -Path $zip -DestinationPath $toolsDir -Force } catch { }
	}
	Remove-Item $zip -ErrorAction SilentlyContinue
	if (-not (Test-Path (Join-Path $tcBin 'x86_64-w64-mingw32-clang++.exe'))) {
		Fail "No se pudo descomprimir el compilador en $toolsDir. Prueba a mover la carpeta del juego a una ruta corta (por ejemplo C:\Juegos)." "The compiler could not be extracted to $toolsDir. Try moving the game folder to a short path (for example C:\Games)."
	}
}
$env:PATH = "$tcBin;$env:PATH"

foreach ($t in $todo) {
$id = $t.Id
$seeds = if (Test-Path (Join-Path $builder "seeds_$id.txt")) { "builder\seeds_$id.txt" } else { 'builder\seeds.txt' }

# 3. Generate C++ from the ROM (runs the game up to its entry point and decodes its code)
Say "${id}: generando el código C++ a partir de tu ROM (unos minutos)..." "${id}: generating C++ code from your ROM (a few minutes)..."
if (Test-Path $genDir) { Remove-Item -Recurse -Force $genDir }
New-Item -ItemType Directory -Force -Path $genDir | Out-Null
$env:VNBA_AOT = '1'
$env:VNBA_TITLE = $id
# relative to the game folder (the executable runs there): avoids problems with non-ASCII paths
$env:VNBA_GENERATE = 'builder\gen'
$env:VNBA_AOT_STATIC = $seeds
$p = Start-Process -FilePath $exe -WorkingDirectory $root -PassThru -Wait
Remove-Item Env:VNBA_AOT, Env:VNBA_GENERATE, Env:VNBA_AOT_STATIC, Env:VNBA_TITLE
if (-not (Test-Path (Join-Path $genDir 'aot_gen_table.cpp'))) {
	Fail "La generación ha fallado (código $($p.ExitCode)). La primera vez hace falta la BIOS @GAME_BIOS_ZIP@ en la carpeta 'data'." "Generation failed (code $($p.ExitCode)). The first time, the BIOS @GAME_BIOS_ZIP@ is needed in the 'data' folder."
}

# 4. Compile
$jobs = [Math]::Max(1, [int]$env:NUMBER_OF_PROCESSORS)
Say "${id}: compilando (puede tardar de 3 a 15 minutos, $jobs núcleos)..." "${id}: compiling (3 to 15 minutes, $jobs cores)..."
if (Test-Path $objDir) { Remove-Item -Recurse -Force $objDir }
New-Item -ItemType Directory -Force -Path $objDir | Out-Null
Push-Location $builder
try {
	& mingw32-make.exe "-j$jobs" --no-print-directory "ID=$id"
	if ($LASTEXITCODE -ne 0) { Fail "Error de compilación." "Compilation error." }
} finally { Pop-Location }

# 5. Clean up the generated sources (they contain code derived from the game)
Remove-Item -Recurse -Force $genDir, $objDir
}
Say "¡Listo! Ya puedes ejecutar @GAME_EXE@.exe" "Done! You can now run @GAME_EXE@.exe"
