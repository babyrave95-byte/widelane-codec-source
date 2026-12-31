# Widelane Codec

Videoformat och program för professionell uppspelning med låg belastning på datorn.

| Program | Vad det gör |
|---|---|
| **WLC Player** | Spelar upp WLC1, WLC2, ProRes, HAP, H.264, NotchLC och DXV3 med ljud, alfa och skarvfri loop. |
| **WLC Batch Transcoder** | Konverterar många filer på en gång mellan formaten. |

Ladda ner de färdiga programmen på [utilities.widelane.se/wlc](https://utilities.widelane.se/wlc).

## Ladda ner

**Mac:** filerna som slutar på `mac-arm64.dmg`. Kräver en Mac med Apple-processor (M1 eller senare) och macOS 15 eller senare.

**Windows:** filerna som slutar på `win-x64.zip`. Kräver 64-bitars Windows 10 (1903) eller senare, en processor med AVX2 (de flesta sedan cirka 2015) och en grafikdrivrutin med OpenGL 3.2. Packa upp hela mappen och starta `.exe`-filen inuti, den behöver filerna bredvid sig. Programmen är inte signerade, så Windows kan visa en blå varningsruta första gången: välj **Mer information** och sedan **Kör ändå**.

Windows-versionen är ny och testad på en PC med Nvidia-grafikkort. Prova den innan den används på riktigt.

Inget annat behöver installeras.

Programmen är inte signerade med ett Apple-utvecklarkonto, så macOS stoppar dem första gången. Försök öppna programmet, gå sedan till **Systeminställningar → Integritet och säkerhet** och välj **Öppna ändå**.

## Vilket format ska jag välja?

![Vilket format ska jag välja?](docs/valj-format.svg)

WLC1 är gjort för lätt uppspelning, inte för små filer. Detaljrikt material i 4K50 tar ungefär 280–370 MB/s på nivån Standard, så flera lager samtidigt kräver en snabb NVMe-disk. Kornigt material kan bli större än i ProRes 4444.

## Compact, Standard, High och Master

![De fyra kvalitetsnivåerna i WLC1](docs/wlc1-kvalitet.svg)

Nivåerna gäller bara WLC1. De styr hur exakt varje pixel sparas. Uppspelningen belastar processorn ungefär lika mycket på alla nivåer, men högre nivåer kräver mer av disken.

- **Compact:** minst filer. Välj den när många lager ska spelas samtidigt eller när disken är långsam.
- **Standard:** rätt val för det mesta. Börja här.
- **High:** för mjuka toningar och stora ytor där du vill ha extra marginal.
- **Master:** högst kvalitet i WLC1, för material som ska bearbetas eller kodas om. Den är inte helt förlustfri.

**WLC1 Master är inte samma sak som WLC2.** Bara WLC2 är helt förlustfritt, så spara originalet i WLC2.

## Formaten i korthet

| Format | Fil | Bitar | Alfa | Läsa | Skapa |
|---|---|---|---|---|---|
| WLC1 | `.mov` | 8, 10, 12 | ja | ja | ja |
| WLC2 | `.wlc` | 8, 10, 12 | ja | ja | ja |
| ProRes 422 HQ | `.mov` | 10 | nej | ja | ja |
| ProRes 4444 | `.mov` | 10 | ja | ja | ja |
| HAP, HAP Alpha | `.mov` | 8 | HAP Alpha | ja | ja |
| H.264 | `.mp4` | 8 | nej | ja | ja |
| NotchLC | `.mov` | 12 | ja | ja | ja |
| DXV3, DXV3 High Quality | `.mov` | 8 | varianterna med Alpha | ja | ja |

NotchLC är ett format från Notch (10bit FX Limited). Kodaren här är vår egen. Den är inte gjord, kontrollerad eller godkänd av Notch, och innehåller ingen kod från dem. Prova filerna i din mediaserver innan de används på riktigt.

Ljudet i NotchLC-filer sparas i 16 bitar och 44,1 eller 48 kHz, eftersom disguise inte spelar annat ljud från videofiler. Mono blir stereo. Fler än två kanaler behålls, men disguise spelar dem inte: använd en separat ljudfil.

DXV3 är Resolumes format. Normal kvalitet räcker oftast. Hög kvalitet ger mjukare toningar men större filer. Kodaren är vår egen, skriven efter FFmpegs öppna kod, och är inte kontrollerad eller godkänd av Resolume.

## Bitfocus Companion

Från version 0.6.0 kan båda programmen styras från Companion, med en egen modul: se [companion-module](companion-module/companion/HELP.md). Från början får bara samma dator styra.

## Bevaka en mapp

Från version 0.8.0 kan WLC Batch Transcoder bevaka en mapp och själv konvertera nya filer med de val som är gjorda.

1. Välj format, kvalitet och utmapp.
2. Klicka på **Watch Folder**, välj mappen och klicka på **Start Watching**.

- Undermappar är med, och behålls i utmappen. Filer som redan är konverterade hoppas över.
- En fil konverteras när den har legat stilla i fem sekunder, så att den hinner kopieras klart.
- Byts en fil ut mot en nyare med samma namn konverteras den igen, och den gamla konverterade filen ersätts.
- Valen är låsta medan bevakningen är på. **Cancel** stänger också av bevakningen.
- Var bevakningen på när programmet stängdes fortsätter den när programmet startas.

## Bygga själv

Kräver Xcode-verktygen och Homebrew.

```bash
brew install cmake ffmpeg sdl2-compat pkgconf
```

Bygg allt och kör alla tester:

```bash
./run_wlc2_checks.sh
```

Gör de två fristående programmen:

```bash
python3 scripts/package_mac.py
```

Programmen och kommandoradsverktyget `wlc-transcode` delar samma codec-kod i `src`, `include` och `wlc2_core_work`.

## Licens

Copyright (C) 2026 Widelane. Koden har licensen GNU GPL version 3 eller senare, se `LICENSE`.

De färdiga programmen innehåller FFmpeg med x264 och x265, som har GPL-licens. Licenserna för LZ4, bc7enc, Dear ImGui och nlohmann/json finns i `THIRD-PARTY.txt`. Länkar till källkoden för exakt de biblioteksversioner som följer med programmen finns i `SOURCE`-filen i varje nedladdning.
