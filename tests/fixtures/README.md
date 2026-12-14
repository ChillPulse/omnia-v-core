# tests/fixtures — audio-фикстуры Stage-2 (FLAC/AAC)

Фикстуры для host-тестов `test_flac_decoder.cpp` и `test_aac_decoder.cpp`.
FLAC-файлы и эталонный PCM (`*.pcm.bin`, `expected_pcm.h`) воспроизводятся
генератором:

```bash
pip install soundfile            # + numpy
python3 tests/gen_audio_fixtures.py
```

## AAC (генератор не умеет — кодек собирается один раз из исходников)

Кодировщик: [fdk-aac](https://github.com/mstorsjo/fdk-aac) (Fraunhofer,
лицензия FDK — только для тестовой генерации, в прошивку НЕ поставляется).

```bash
git clone --depth 1 https://github.com/mstorsjo/fdk-aac.git /tmp/fdk
cd /tmp/fdk
# Сборка без cmake/autotools: все исходники cpp/lib* (кроме arm/mips/x86),
# include-директории каждой библиотеки (include/ и src/).
find cpp/libAACdec cpp/libAACenc cpp/libArithCoding cpp/libDRCdec cpp/libFDK \
     cpp/libMpegTPDec cpp/libMpegTPEnc cpp/libPCMutils cpp/libSACdec \
     cpp/libSACenc cpp/libSBRdec cpp/libSBRenc cpp/libSYS \
     -name '*.cpp' -o -name '*.c' | grep -vE '/(arm|mips|x86|ppc)/' > srcs.txt
INC=$(for d in cpp/libAACdec cpp/libAACenc cpp/libArithCoding cpp/libDRCdec \
               cpp/libFDK cpp/libMpegTPDec cpp/libMpegTPEnc cpp/libPCMutils \
               cpp/libSACdec cpp/libSACenc cpp/libSBRdec cpp/libSBRenc cpp/libSYS; do
        for sub in include src; do [ -d "$d/$sub" ] && printf " -I%s/%s" "$d" "$sub"; done
      done)
mkdir -p obj
xargs -P8 -I{} bash -c \
  'f="$1"; o=obj/$(echo "$f" | tr "/" "_" | sed "s/\.[cC][pP]*[p]*$/.o/");
   case "$f" in *.c) gcc -std=c99 -O1 -c "$f" '"$INC"' -o "$o";; \
                *)   g++ -std=c++11 -O1 -c "$f" '"$INC"' -o "$o";; esac' _ \
  {} < srcs.txt
ar rcs libfdk.a obj/*.o
gcc -std=gnu99 -O1 -I. -Icpp $INC aac-enc.c wavreader.c libfdk.a -lstdc++ -lm -o aac-enc
```

Исходный тон (0.4 с, стерео440/660 Гц, PCM_16):

```python
import numpy as np, soundfile as sf
t = np.arange(int(44100*0.4))/44100
st = np.stack([0.5*np.sin(2*np.pi*440*t), 0.35*np.sin(2*np.pi*660*t)], axis=1)
sf.write('in44.wav', st, 44100, subtype='PCM_16')          # и in48.wav @48000
```

Генерация фикстур (после сборки `aac-enc`):

```bash
./aac-enc -r 128 in44.wav tests/fixtures/tone_44k1_lc.aac    # AAC-LC 44,1
./aac-enc -t 5 -r 64 in44.wav tests/fixtures/tone_44k1_he.aac # HE-AAC: ADTS-ядро 22,05 → выход 44,1
./aac-enc -t 5 -r 64 in48.wav tests/fixtures/tone_48k_he.aac  # HE-AAC: ADTS-ядро 24 → выход 48
```

Проверка ADTS-частоты: байты 2..3, `sf_index = (b[2] >> 2) & 0x0F`
(таблица: 4→44100, 7→22050, 6→24000).

## Состав

| Файл | Что проверяет |
|---|---|
| `tone_44k1_16.flac` (+`.pcm.bin`) | native FLAC16 бит, эталон PCM байт-в-байт |
| `tone_44k1_24.flac` (+`.pcm.bin`) | 24 бита, выравнивание `value<<8` (LSB@8) |
| `tone_44k1_16.ogg` (+`.pcm.bin`) | Ogg-FLAC (ручной муксер RFC 9639 в генераторе) |
| `tone_22k05_16.flac` (+`.pcm.bin`) | нативная Fs 22,05 кГц → ресамплер → 44,1 |
| `tone_44k1_16_junk.flac` | мусорный префикс — не выбирать FLAC (детектор) |
| `tone_44k1_16_badmid.flac` | порча кадра — терпимый пропуск (tolerant) |
| `tone_44k1_lc.aac` | AAC-LC ADTS 44,1 кГц |
| `tone_44k1_he.aac` | HE-AAC: ядро 22,05 кГц → выход 44,1 кГц (SBR) |
| `tone_48k_he.aac` | HE-AAC: ядро 24 кГц → выход 48 кГц (SBR) |
