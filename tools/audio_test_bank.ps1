# Build a listening-test clip bank for the button: audio\test_audio.bin (flashed by Upload with
# custom_audio = upload in platformio.ini) and audio\test_audio.txt (the numbered list: load it in the control
# page's clip section to label the buttons).
#
#   powershell -File tools\audio_test_bank.ps1 -Bank codec    sample rate (real PDM 48k vs 32k) and ADPCM bits,
#                                                              music and two voices
#   powershell -File tools\audio_test_bank.ps1 -Bank bass     high-pass / psychoacoustic bass cut-offs, and
#                                                              quiet playback with the bass boosted
#
# Clips play raw on the button (volume, then a hard limit at full scale; no soft knee), so at 100 % volume they
# reach the PDM exactly as made here. Play one from the page; playing another keeps the time position.
param([ValidateSet("codec", "bass")][string]$Bank = "codec",
      [string]$Music = "audio\test_audio.wav", [double]$Start = 2,
      [string]$Voices = "audio\voice kokoro\combined")
$ErrorActionPreference = 'Stop'

if (-not (Get-Command gcc -ErrorAction SilentlyContinue)) {
    $env:PATH = "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin;$env:PATH"
}
New-Item -ItemType Directory -Force build, build\clips | Out-Null
gcc -O3 -march=native -std=c11 -Wall -Isrc tools/audio_preview.c src/adpcm.c -lm -o build/audio_preview.exe
if ($LASTEXITCODE) { throw "build failed" }
gcc -O2 -std=c11 -Wall tools/audio_bank.c -o build/audio_bank.exe
if ($LASTEXITCODE) { throw "build failed" }
Remove-Item build\clips\*.clip -ErrorAction SilentlyContinue

$list = @()
$n = 0
# One clip: a name (23 characters at most), the source and audio_preview options.
function Clip([string]$name, [string]$src, [string]$opts) {
    $script:n++
    $file = "build\clips\{0:D2}.clip" -f $script:n
    $a = @($opts -split ' ' | Where-Object { $_ })
    & .\build\audio_preview.exe $src "build\clips\preview.wav" @a --clip $file | Out-Null
    if ($LASTEXITCODE) { throw "audio_preview failed on $name" }
    $script:list += "$name | $file"
}

$m = "--start $Start --seconds 9"
if ($Bank -eq "codec") {
    Clip "music 48k PCM16 (ref)" $Music "$m --rate 48000"
    Clip "music 32k PCM16" $Music "$m --rate 32000"
    Clip "music 48k ADPCM4" $Music "$m --rate 48000 --codec adpcm4"
    Clip "music 48k ADPCM3" $Music "$m --rate 48000 --codec adpcm3"
    Clip "music 48k ADPCM2" $Music "$m --rate 48000 --codec adpcm2"
    Clip "music 32k ADPCM4" $Music "$m --rate 32000 --codec adpcm4"
    Clip "music 32k ADPCM3" $Music "$m --rate 32000 --codec adpcm3"
    Clip "music 32k ADPCM2" $Music "$m --rate 32000 --codec adpcm2"
    # The voices are 24 kHz sources, so 24k PCM16 is the lossless reference.
    foreach ($v in "af_heart", "am_onyx") {
        $src = "$Voices\lines-$v.wav"
        $s = $v.Substring(3)
        Clip "$s 24k PCM16 (ref)" $src "--seconds 8 --rate 24000"
        Clip "$s 32k ADPCM4" $src "--seconds 8 --rate 32000 --codec adpcm4"
        Clip "$s 32k ADPCM3" $src "--seconds 8 --rate 32000 --codec adpcm3"
        Clip "$s 24k ADPCM4" $src "--seconds 8 --rate 24000 --codec adpcm4"
        Clip "$s 24k ADPCM3" $src "--seconds 8 --rate 24000 --codec adpcm3"
    }
} else {
    # All 32k ADPCM6 (36 dB SNR, 24 kB/s), so only the processing differs. Each is peak-normalised like a shipped
    # clip (so a high-pass also makes it louder), except the quiet ones, which keep their level as a volume would.
    $c = "--rate 32000 --codec adpcm6"
    $mm = "--start $Start --seconds 10"
    Clip "original" $Music "$mm $c"
    Clip "hp 100" $Music "$mm $c --hp 100"
    Clip "hp 150" $Music "$mm $c --hp 150"
    Clip "hp 200" $Music "$mm $c --hp 200"
    Clip "hp 300" $Music "$mm $c --hp 300"
    Clip "pbass 150 x0.5" $Music "$mm $c --pbass 150:0.5:replace"
    Clip "pbass 150 x1" $Music "$mm $c --pbass 150:1:replace"
    Clip "pbass 300 x0.5" $Music "$mm $c --pbass 300:0.5:replace"
    Clip "pbass 300 x1" $Music "$mm $c --pbass 300:1:replace"
    # Quiet: the bass boosted by a Linkwitz transform from 850 Hz down to 300 / 150 Hz (+18 / +30 dB at most),
    # with a high-pass at 0.7x that so nothing goes into the sub-bass. Their peaks stay under -7 dBFS (checked
    # by audio_preview), inside the 2.0 V the datasheet tests the speaker at.
    Clip "quiet -30 original" $Music "$mm $c --keep-level --gain -30"
    Clip "quiet -30 bass +18" $Music "$mm $c --keep-level --gain -30 --lt 850:1:300:0.707 --hp 210"
    Clip "quiet -30 bass +30" $Music "$mm $c --keep-level --gain -30 --lt 850:1:150:0.707 --hp 105"
    Clip "quiet -40 original" $Music "$mm $c --keep-level --gain -40"
    Clip "quiet -40 bass +30" $Music "$mm $c --keep-level --gain -40 --lt 850:1:150:0.707 --hp 105"
}

$list | Set-Content -Encoding ascii build\clips\list.txt
& .\build\audio_bank.exe audio\test_audio.bin build\clips\list.txt
if ($LASTEXITCODE) { throw "audio_bank failed" }
