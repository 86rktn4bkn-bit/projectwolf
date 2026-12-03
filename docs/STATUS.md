# Status / Übergabe

_Letzte Aktualisierung: 03.12.2026, 18:53_

## Kurzfassung

| Bereich | Stand |
| --- | --- |
| XEX laden (Devkit-Verschlüsselung, Basic-Kompression) | ✅ |
| PowerPC → C++ (XenonRecomp, 75.643 Funktionen, 280 Sprungtabellen) | ✅ kompiliert vollständig |
| Kernel-Ersatz (258 Importe: Threads, Events, Dateien, Speicher, XAM, Netzwerk-Stubs) | ✅ erste Version |
| Spielstart | ✅ bootet: Job-Threads, Loader, Renderer-, Sound- und Streaming-Threads laufen, Config-Dateien und `.resources` werden gelesen |
| GPU-Frontend (PM4-Ringpuffer, Fences, Interrupts, VdSwap) | 🟡 läuft kurz mit ~10 FPS (Swaps), dann hakt die Callback-Synchronisation |
| Fenster + Tastatur/Controller (Windows) | ✅ Fenster zeigt Status, Eingaben gehen an XInput/Keystroke-API |
| **Rendering (Xenos → D3D12)** | ❌ noch nicht begonnen |
| Audio-Ausgabe / XMA-Dekodierung | ❌ Callbacks laufen, Ton wird verworfen |

## Hier weitermachen

1. [ ] **D3D-Callback-Block** (`0xABE03000`, 32 Byte, `MmAllocatePhysicalMemoryEx size 20 protect 204`):
       Der Ring enthält `WAIT_REG_MEM [3000]==Maske, [3014]==Param, [3010]==Callback`, dann `INTERRUPT Maske`,
       dann `WAIT [3000]==0`. Der Interrupt-Handler (`0x82FB70A0`, Quelle 1) ruft den Callback und löscht das
       CPU-Bit in `[3000]` – das klappt jetzt (CPU-Nummer wird in PCR+0x10C gesetzt).
       Problem: Beim zweiten Request in Folge steht in `[3000]` noch 0 statt 0x20 → `WAIT` läuft nach 500 ms
       in den Timeout, danach liest der Command-Processor Müll (Opcode 7F, 0x0BADF00D).
       Ideen: Timeout entfernen/verlängern und prüfen, welcher CPU-Thread den Block schreibt und worauf er
       wartet (Interrupts laufen synchron im CP-Thread – evtl. muss der Callback asynchron laufen).
2. [ ] ~10 s Hänger beim Start (zwischen `Keyboard Input Thread` und `LoadScreen`) – vermutlich ein Wait mit Timeout.
3. [ ] `XamVoiceSetMicArrayIdleUsers` (dynamisch über XexGetProcedureAddress) implementieren (stub reicht).
4. [ ] PM4-Opcodes 0x62/0x63 (Bin-Masken) still ignorieren.
5. [ ] XMA-Kontexte (Audio-Hardware ab `0x7FEA0000`) emulieren, falls XAudio2 darauf wartet.
6. [ ] Renderer: Xenos-Shader-Microcode übersetzen, Render-Targets/EDRAM, Texturen (Tiling), Draws → D3D12.
7. [ ] Megatexture / `virtualtextures\*.pages` (beim alten Port fehlte sie → graue Oberflächen).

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
