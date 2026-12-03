# Status / Übergabe

_Letzte Aktualisierung: 03.12.2026, 19:10_

## Kurzfassung

| Bereich | Stand |
| --- | --- |
| XEX laden (Devkit-Verschlüsselung, Basic-Kompression) | ✅ |
| PowerPC → C++ (XenonRecomp, 75.643 Funktionen, 280 Sprungtabellen) | ✅ kompiliert vollständig |
| Kernel-Ersatz (258 Importe: Threads, Events, Dateien, Speicher, XAM, Netzwerk-Stubs) | ✅ erste Version |
| Spielstart | ✅ bootet: Job-Threads, Loader, Renderer-, Sound- und Streaming-Threads laufen, Config-Dateien und `.resources` werden gelesen |
| GPU-Frontend (PM4-Ringpuffer, Fences, Interrupts, VdSwap) | ✅ stabil 60 FPS (Swaps), ~33 Draws pro Frame, keine Timeouts mehr |
| Fenster + Tastatur/Controller (Windows) | ✅ Fenster zeigt Status, Eingaben gehen an XInput/Keystroke-API |
| **Rendering (Xenos → D3D12)** | ❌ noch nicht begonnen |
| Audio-Ausgabe / XMA-Dekodierung | ❌ Callbacks laufen, Ton wird verworfen |

## Hier weitermachen

1. [ ] **Renderer (D3D12)** – das Spiel läuft jetzt stabil in seiner Hauptschleife (60 Swaps/s), es fehlt nur die Ausgabe:
       - Xenos-Shader-Microcode (`IM_LOAD`/`IM_LOAD_IMMEDIATE`) → HLSL/DXIL übersetzen
       - Register-State (Render-Targets, Viewport, Blend, Depth) aus dem Registerfile lesen
       - Vertex-Fetch (Fetch-Konstanten 0x4800+), Texturen (Tiling, DXT/CTX1-Formate)
       - EDRAM-Resolves → Frontbuffer, Present im Fenster
2. [ ] Start dauert ~10 s: das Spiel legt `cache:\FileCache000-484.bin` an, eine Datei pro Vblank (16,7 ms).
       Vermutlich Absicht (Lade-Schleife wartet pro Datei auf Vblank) – evtl. Dateien vorab anlegen/größe prüfen.
3. [ ] `XamVoiceSetMicArrayIdleUsers` (dynamisch über XexGetProcedureAddress) implementieren (stub reicht).
4. [ ] XMA-Kontexte (Audio-Hardware ab `0x7FEA0000`) emulieren, Audio-Ausgabe (WASAPI/XAudio2).
5. [ ] Megatexture / `virtualtextures\*.pages` (beim alten Port fehlte sie → graue Oberflächen).
6. [ ] Mit `--args "+devmap c03p3"` (landet in `devkit:\Tungsten\cmdline.txt`) testen, ob die Karte direkt lädt.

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
- **Ringpuffergröße:** `VdInitializeRingBuffer(ptr, log2)` – die Größe ist `1 << (log2 + 3)` **Bytes**
  (hier 32 KB = 8192 Dwords). Mit falscher Größe liest der CP alte Ringdaten erneut → Chaos.
- D3D-Callbacks: Request steht in den Scratch-Registern (Write-back nach `SCRATCH_ADDR`, Block `0xABE03000`),
  `INTERRUPT`-Maske = CPU-Nummern; der Handler braucht die richtige CPU-Nummer in PCR+0x10C.
- GPU-Statusregister, die die CPU direkt liest (0x0F00, 0x0F01, 0x194C, **0x1951 = vblank**, 0x1961) werden
  im Vsync-Thread gesetzt; ohne 0x1951 läuft die Vblank-Verarbeitung im D3D-Interrupt-Handler nie.
- `VdSwap`: Breite/Höhe kommen als Werte (Stack 0x54/0x5C), nicht als Zeiger.
- Das Spiel liest seine Kommandozeile aus `devkit:\Tungsten\cmdline.txt` → `--args` schreibt dort hinein.
- Gelesene Pfade beim Start: `DEVKIT:\Tungsten\cmdline.txt`, `DEVKIT:\ZION-SAVES\base\*` (Overrides), dann `GAME:\base\*`.

## Test unter Linux (Container)

```
cmake -S . -B build-linux -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DWOLF_XEX_PATH=/pfad/Tungsten.xex
ninja -C build-linux projectwolf
./build-linux/projectwolf --game <dump-ordner> --data /tmp/wolfdata --headless [--trace]
```
Abstürze werden mit Gast-Adresse und `sub_XXXXXXXX`-Aufrufkette ins Log geschrieben.
