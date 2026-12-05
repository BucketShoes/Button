# Render the listening playlists into audio\preview\ (each folder gets an .m3u and a summary.txt):
#   formats-music, formats-voice-<name>: storage formats (PCM / mu-law / ADPCM at several rates), via the firmware upsampler
#   bass-music: high-pass sweep, psychoacoustic bass, inverse speaker EQ (Linkwitz transform)
#   bass-music-speaker: the same through a simple speaker model, for headphones
#   downmix-music: stereo -> mono methods, from the stereo original
#   synth-rate: every synth sound at 48 / 32 / 24 kHz output, in one folder, interleaved for A/B
# Every file is a 48 kHz mono WAV of what the button would play. To hear one on the button:
#   py tools\make_test_audio.py "<file>.wav" audio\test_audio.bin   (then Upload with custom_audio = upload)
#
#   powershell -File tools\audio_previews.ps1 [-Music audio\test_audio.wav] [-Voices dir1,dir2]
param([string]$Music = "audio\test_audio.wav",
      [string[]]$Voices = @("audio\voice samples", "audio\voice kokoro\combined"),
      [string]$Stereo = "audio\music_stereo.wav", [string]$StereoMp3 = "music test.mp3",
      [string]$Out = "audio\preview")
$ErrorActionPreference = 'Stop'

if (-not (Get-Command gcc -ErrorAction SilentlyContinue)) {
    $env:PATH = "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin;$env:PATH"
}
New-Item -ItemType Directory -Force build | Out-Null
gcc -O3 -march=native -std=c11 -Wall -Isrc tools/audio_preview.c src/adpcm.c -lm -o build/audio_preview.exe
if ($LASTEXITCODE) { throw "build failed" }
foreach ($r in 48000, 32000, 24000) {
    gcc -O2 -std=c11 -Wall -ffp-contract=off "-DSYNTH_SR=$r" -Isrc src/synth.c src/sounds.c tools/render_sounds.c -lm -o "build/render_sounds_$r.exe"
    if ($LASTEXITCODE) { throw "build failed" }
}

# Playlists without a BOM (Windows PowerShell's utf8 adds one, which some players reject).
function Write-Playlist([string]$dir, [string[]]$names) {
    [IO.File]::WriteAllLines((Join-Path (Resolve-Path $dir).Path "playlist.m3u"), $names)
}

function Render([string]$src, [string]$dir, $list) {
    New-Item -ItemType Directory -Force $dir | Out-Null
    Remove-Item "$dir\*.wav", "$dir\*.m3u", "$dir\summary.txt" -ErrorAction SilentlyContinue
    $names = @(); $lines = @(); $i = 0
    foreach ($e in $list) {
        $name = "{0:D2} {1}.wav" -f $i++, $e[0]
        $a = @($e[1] -split ' ' | Where-Object { $_ })
        $lines += & .\build\audio_preview.exe $src "$dir\$name" @a
        if ($LASTEXITCODE) { throw "audio_preview failed on $name" }
        $names += $name
    }
    Write-Playlist $dir $names
    [IO.File]::WriteAllLines((Join-Path (Resolve-Path $dir).Path "summary.txt"), [string[]]$lines)
    $lines | Write-Output
}

$formats = @(
    @('original', ''),
    @('pcm16 32k', '--rate 32000'),
    @('pcm16 24k', '--rate 24000'),
    @('pcm16 16k', '--rate 16000'),
    @('mulaw 32k', '--rate 32000 --codec mulaw'),
    @('mulaw 24k', '--rate 24000 --codec mulaw'),
    @('adpcm4 48k', '--rate 48000 --codec adpcm4'),
    @('adpcm6 32k', '--rate 32000 --codec adpcm6'),
    @('adpcm3 48k', '--rate 48000 --codec adpcm3'),
    @('adpcm6 24k', '--rate 24000 --codec adpcm6'),
    @('adpcm4 32k', '--rate 32000 --codec adpcm4'),
    @('adpcm5 24k', '--rate 24000 --codec adpcm5'),
    @('adpcm2 48k', '--rate 48000 --codec adpcm2'),
    @('adpcm3 32k', '--rate 32000 --codec adpcm3'),
    @('adpcm4 24k', '--rate 24000 --codec adpcm4'),
    @('adpcm3 24k', '--rate 24000 --codec adpcm3'),
    @('adpcm4 16k', '--rate 16000 --codec adpcm4'),
    @('adpcm2 32k', '--rate 32000 --codec adpcm2')
)

"== formats-music"
Render $Music "$Out\formats-music" $formats

$vi = 0
foreach ($vd in $Voices) {
    foreach ($v in Get-ChildItem "$vd\*.wav") {
        $short = if ($v.BaseName -match '-([^-]+)$') { $Matches[1].ToLower() } else { "voice$vi" }
        $vi++
        "== formats-voice-$short"
        Render $v.FullName "$Out\formats-voice-$short" ($formats + @(
            @('hp 200', '--hp 200'),
            @('hp 400', '--hp 400'),
            @('adpcm4 24k hp 300', '--rate 24000 --codec adpcm4 --hp 300')))
    }
}

$bass = @(
    @('original', ''),
    @('hp 60', '--hp 60'),
    @('hp 100', '--hp 100'),
    @('hp 150', '--hp 150'),
    @('hp 200', '--hp 200'),
    @('hp 300', '--hp 300'),
    @('hp 400', '--hp 400'),
    @('hp 600', '--hp 600'),
    @('pbass 120 x1 add', '--pbass 120:1'),
    @('pbass 120 x1 replace', '--pbass 120:1:replace'),
    @('pbass 150 x1 replace', '--pbass 150:1:replace'),
    @('pbass 200 x0.5 add', '--pbass 200:0.5'),
    @('pbass 200 x1 add', '--pbass 200:1'),
    @('pbass 200 x1 replace', '--pbass 200:1:replace'),
    @('pbass 300 x1 add', '--pbass 300:1'),
    @('pbass 300 x1 replace', '--pbass 300:1:replace'),
    @('pbass 300 x2 replace', '--pbass 300:2:replace'),
    @('inverse EQ 850 to 600', '--lt 850:1:600:0.707'),
    @('inverse EQ 850 to 450', '--lt 850:1:450:0.707'),
    @('inverse EQ 850 to 300', '--lt 850:1:300:0.707'),
    @('inverse EQ 850 to 300 hp 150', '--lt 850:1:300:0.707 --hp 150'),
    @('inverse EQ 850 to 450 pbass 300', '--lt 850:1:450:0.707 --pbass 300:1')
)

"== bass-music"
Render $Music "$Out\bass-music" $bass

# The same through the simple speaker model (4th-order high-pass at 650 Hz: the datasheet's trend), for
# headphones. All at -1 dB (the filter's overshoot); the first file is the original without the model.
"== bass-music-speaker"
$sim = @(, @('original, no speaker sim', '--gain -1'))
foreach ($e in $bass) { $sim += , @("$($e[0]) via speaker", "$($e[1]) --speaker --gain -1") }
Render $Music "$Out\bass-music-speaker" $sim

# For tools\abx.html (blind compare), all through the simple speaker model, for headphones.
# abx-bass: high-pass vs psychoacoustic bass (replace) at 150 / 300 / 450 Hz against the original.
"== abx-bass"
$ab = @(, @('original', '--speaker --gain -1'))
foreach ($f in 150, 300, 450) {
    $ab += , @("hp $f", "--hp $f --speaker --gain -1")
    $ab += , @("pbass $f x0.5", "--pbass ${f}:0.5:replace --speaker --gain -1")
    $ab += , @("pbass $f x1", "--pbass ${f}:1:replace --speaker --gain -1")
}
Render $Music "$Out\abx-bass" $ab

# abx-quiet: at -30 dB, flat vs the bass boosted (Linkwitz transform from 850 Hz down to 450 / 300 / 150 Hz, with
# a high-pass at 0.7x that so the boost doesn't go into the sub-bass), plus full volume flat for reference.
# Not re-normalised (--keep-level), as a volume setting would be.
"== abx-quiet"
Render $Music "$Out\abx-quiet" @(
    @('quiet -30 dB, original', '--keep-level --gain -30 --speaker'),
    @('quiet -30 dB, bass +11 dB to 450', '--keep-level --gain -30 --lt 850:1:450:0.707 --hp 315 --speaker'),
    @('quiet -30 dB, bass +18 dB to 300', '--keep-level --gain -30 --lt 850:1:300:0.707 --hp 210 --speaker'),
    @('quiet -30 dB, bass +30 dB to 150', '--keep-level --gain -30 --lt 850:1:150:0.707 --hp 105 --speaker'),
    @('full volume, original', '--keep-level --speaker'))

# Stereo to mono, from the stereo original (decoded once from the MP3 with Windows' decoder).
if (-not (Test-Path $Stereo) -and (Test-Path $StereoMp3)) {
    $dir = (Resolve-Path (Split-Path $Stereo)).Path
    powershell -ExecutionPolicy Bypass -File tools\transcode.ps1 -Src (Resolve-Path $StereoMp3).Path -OutDir $dir -OutName (Split-Path $Stereo -Leaf) | Out-Null
}
if (Test-Path $Stereo) {
    "== downmix-music"
    Render $Stereo "$Out\downmix-music" @(
        @('plain, L+R', '--downmix plain'),
        @('energy-preserving', '--downmix energy'),
        @('phase-aligned', '--downmix phase'),
        @('left only', '--downmix left'),
        @('right only', '--downmix right'),
        @('side, L-R, what plain cancels', '--downmix side'),
        @('plain via speaker', '--downmix plain --speaker --gain -1'),
        @('energy-preserving via speaker', '--downmix energy --speaker --gain -1'),
        @('phase-aligned via speaker', '--downmix phase --speaker --gain -1'))
}

"== synth-rate"
# One folder, "<sound> 48k.wav" / "32k" / "24k", so each sound's three rates sort together.
$sr = "$Out\synth-rate"
Remove-Item -Recurse $sr -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $sr | Out-Null
foreach ($r in 48000, 32000, 24000) {
    $k = "$($r / 1000)k"
    $tmp = Join-Path $sr "tmp$k"
    New-Item -ItemType Directory -Force $tmp | Out-Null
    & (Join-Path "build" "render_sounds_$r.exe") $tmp | Out-Null
    foreach ($f in Get-ChildItem (Join-Path $tmp "*.wav")) { Move-Item $f.FullName (Join-Path $sr "$($f.BaseName) $k.wav") }
    Remove-Item -Recurse $tmp
}
$pl = @()
foreach ($b in Get-ChildItem (Join-Path $sr "* 48k.wav") | Sort-Object Name | ForEach-Object { $_.Name -replace ' 48k\.wav$', '' }) {
    foreach ($k in '48k', '32k', '24k') { $pl += "$b $k.wav" }
}
Write-Playlist $sr $pl
"synth-rate: $($pl.Count) files (48k, 32k, 24k of each sound in turn)"
