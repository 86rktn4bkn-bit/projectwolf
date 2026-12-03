# Status / Übergabe

_Letzte Aktualisierung: 03.12.2026_

## Kurzfassung

| Bereich | Stand |
| --- | --- |
| XEX laden (Devkit-Verschlüsselung, Basic-Kompression) | ✅ |
| PowerPC → C++ (XenonRecomp, 75.643 Funktionen, 280 Sprungtabellen) | ✅ kompiliert vollständig |
| Kernel-Ersatz (258 Importe: Threads, Events, Dateien, Speicher, XAM, Netzwerk-Stubs) | ✅ erste Version |
| Spielstart | ✅ bootet: Job-Threads, Loader, Renderer-, Sound- und Streaming-Threads laufen, Config-Dateien und `.resources` werden gelesen |
| GPU-Frontend (PM4-Ringpuffer, Fences, Interrupts, VdSwap) | ✅ Grundgerüst, Draws werden gezählt |
| Fenster + Tastatur/Controller (Windows) | ✅ Fenster zeigt Status, Eingaben gehen an XInput/Keystroke-API |
| **Rendering (Xenos → D3D12)** | ❌ noch nicht begonnen |
| Audio-Ausgabe / XMA-Dekodierung | ❌ Callbacks laufen, Ton wird verworfen |

## Hier weitermachen

1. [ ] Laufenden Boot weiter verfolgen (`projectwolf.log`): wo bleibt das Spiel hängen bzw. stürzt ab?
       Unter Linux im Container: `./projectwolf --game <dump> --headless` (siehe unten).
2. [ ] `devkit:\Tungsten\cmdline.txt` wird vom Spiel gelesen → `--args` dort hineinschreiben
       (z. B. `+devmap c03p3`), damit die Karte direkt startet.
3. [ ] XMA-Kontexte (Audio-Hardware ab `0x7FEA0000`) emulieren, falls XAudio2 darauf wartet.
4. [ ] Renderer: Xenos-Shader-Microcode übersetzen (Vertex/Pixel), Render-Targets/EDRAM, Texturen
       (Tiling, Formate), Draws → D3D12.
5. [ ] Megatexture / `virtualtextures\*.pages` (beim alten Port fehlte sie → graue Oberflächen).

## Wichtige Erkenntnisse

- `Tungsten.xex` ist ein **Devkit-Build**: AES-Schlüssel ist der Null-Schlüssel (in `XenonUtils/xex.cpp` ergänzt).
- XenonAnalyse findet die Sprungtabellen dieses Builds nicht (andere Befehlsreihenfolge, `nop`s).
  → eigener Analyzer `tools/find_switch_tables.py` + `config/switch_tables_manual.toml`.
- Blatt-Funktionen ohne `.pdata` mit Switch werden vom Recompiler zu früh beendet
  → `ExtendForSwitchTables` in `recompiler.cpp`.
- Aufräum-/Exception-Funclets bekommen den Eltern-Frame in `r12` und lesen die nicht-flüchtigen
  Register des Aufrufers → `non_argument_as_local`/`non_volatile_as_local` müssen **aus** sein.
- `mftb` läuft über `PPCQueryTimebase()` mit 50 MHz (sonst läuft die Spielzeit falsch).
- Indirekte Aufrufe laufen über `WolfIndirectCall` (unbekannte Ziele werden geloggt statt abzustürzen).
- XAudio-Callback bekommt einen **Zeiger** auf das Argument (wie in Xenia).
- `VdHSIOCalibrationLock` muss als freie Critical Section (LockCount −1) vorbelegt sein.
- Der gesamte physische Speicher (0xA0000000–0xBFFFFFFF) und das MMIO-Fenster (0x7F000000+) sind immer committed.
- Gelesene Pfade beim Start: `DEVKIT:\Tungsten\cmdline.txt`, `DEVKIT:\ZION-SAVES\base\*` (Overrides), dann `GAME:\base\*`.

## Test unter Linux (Container)

```
cmake -S . -B build-linux -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DWOLF_XEX_PATH=/pfad/Tungsten.xex
ninja -C build-linux projectwolf
./build-linux/projectwolf --game <dump-ordner> --data /tmp/wolfdata --headless [--trace]
```
Abstürze werden mit Gast-Adresse und `sub_XXXXXXXX`-Aufrufkette ins Log geschrieben.
