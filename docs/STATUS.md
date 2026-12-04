# Status / Übergabe

_Letzte Aktualisierung: 04.12.2026, 22:10_

## Kurzfassung

| Bereich | Stand |
| --- | --- |
| XEX laden (Devkit-Verschlüsselung, Basic-Kompression) | ✅ |
| PowerPC → C++ (XenonRecomp, 75.643 Funktionen, 280 Sprungtabellen) | ✅ kompiliert vollständig |
| Kernel-Ersatz (258 Importe: Threads, Events, Dateien, Speicher, XAM, Netzwerk-Stubs) | ✅ erste Version |
| Spielstart | ✅ bootet: Job-Threads, Loader, Renderer-, Sound- und Streaming-Threads laufen, Config-Dateien und `.resources` werden gelesen |
| GPU-Frontend (PM4-Ringpuffer, Fences, Interrupts, VdSwap) | ✅ stabil 60 FPS (Swaps), ~33 Draws pro Frame, keine Timeouts mehr |
| Fenster + Tastatur/Controller (Windows) | ✅ Eingaben gehen an XInput/Keystroke-API |
| Shader-Übersetzer (Xenos-Microcode → HLSL SM5) | ✅ 11 gedumpte Shader übersetzen und kompilieren fehlerfrei |
| **Rendering (Xenos → D3D12)** | 🟡 v1 läuft auf Marcos PC: Titelbild, Hauptmenü und Dev-Menü sichtbar, 30–60 FPS, 0 übersprungene Draws |
| Debug-Overlay (Dear ImGui, F1) | ✅ Performance, Map-Loader, Konsole, Renderer, Log (auf Hardware noch nicht gesehen) |
| Audio-Ausgabe / XMA-Dekodierung | ❌ Callbacks laufen, Ton wird verworfen |

## Hier weitermachen

**Stand 04.12.2026 nachts:** Level c03p3 lädt und läuft (Linux headless 60 FPS, ~300 Draws/Bild).
Behoben: Occlusion Queries (EVENT_WRITE_ZPD → RB_SAMPLE_COUNT_ADDR = Register 0x2325, Marker 0xFFFFFEED)
und Spiegel des physischen Speichers bei 0xC0000000/0xE0000000. Nach dem Laden wartet das Spiel auf
**A (Enter)** – vorher ist nur ein graues Ladebild zu sehen.

000000000000. [ ] **Stand 04.12. ~22:20 – HIER WEITERMACHEN (zuerst lesen):**
       - Marcos Log mit EXE e5bbe62: erstes Level-Bild → `Close` = **E_INVALIDARG** (ungültiger Aufruf in der Liste,
         nach 3,1 s Texturkonvertierung), danach jedes Bild `Close` = E_FAIL (Liste nach Fehler unbrauchbar).
         Jetzt: nach Fehlschlag neue Command-List; **D3D12 Agility SDK 1.621.0** (D3D12Core.dll + d3d12SDKLayers.dll,
         aus Marcos Download, Lizenz erlaubt Weitergabe) wird im Ordner `D3D12\` neben der EXE mitgeliefert, die EXE
         exportiert `D3D12SDKVersion=621` / `D3D12SDKPath`; `Diagnose-starten.bat` setzt `WOLF_D3D12_DEBUG=1` → echte
         Microsoft-Prüfschicht ohne „Grafiktools“, Meldungen als `D3D12 debug ERROR #id:` im Log (bis 400).
         Paket nur im Container (/tmp/agility, nicht im Repo). **Nächster Schritt: Log aus Diagnose-Lauf auswerten,
         die genannte Zeile fixen** (Verdacht Textur-Upload/Resolve am Levelstart).
00000000000. [ ] **Stand 04.12. ~22:10 – HIER WEITERMACHEN (zuerst lesen):**
       - **Marcos Log 22:01 (EXE b3d8341):** Device removed (0x887A0001) jetzt **sofort beim ersten Bild im Level**
         (vorher erst nach ~55 s), DRED: keine Breadcrumbs, kein Page-Fault → keine GPU-Hängung, sondern ein vom
         Runtime abgewiesener Aufruf. Verdacht: neuer `UploadTextureRegion` kopierte BC-Mips < 4x4 mit Box (alter
         Code nahm dort `nullptr`) – behoben (`tinyBc`). Prüfer war dort zu großzügig – verschärft. Linux-Prüfer
         fand den Fall im Linux-Ablauf nicht (andere Texturen als bei Marco über das Menü) → **nicht bewiesen**.
         Neu: `Close()`-Ergebnis wird geprüft, abgewiesene Listen werden nicht ausgeführt (Bild verworfen, Log
         „command list rejected“) → Gerät bleibt erhalten. EXE mit diesen Änderungen an Marco geschickt.
         Nächster Schritt: Marcos nächstes Log: „command list rejected“? Wenn ja: Ursache eingrenzen (z. B.
         Close nach jedem Upload/Draw testweise, nur bei `WOLF_D3D12_BISECT=1`). Wenn weiter Device removed ohne
         Breadcrumbs: Agility-SDK-Debug-Layer (D3D12SDKLayers.dll) mitliefern.
       - **Einfarbige Welt, zweite Ursache:** Soft-Renderer-Pixel-Trace (`WOLF_SOFT_PIXEL=800,450`, jetzt auch mit
         Dreiecks-Eckwerten) zeigt: Welt-Draws (PS 25 Instr., Texturen 2048x2048 fmt 20 + 2048x512 fmt 18 + 2x 16x16
         fmt 2) bekommen **Interpolanten = 0** an allen drei Eckpunkten des Dreiecks (o0 = (0,0)). Ein VS-Trace
         (`WOLF_SOFT_VTRACE_PSN=25`, neuer Auslöser: erster Draw mit 25-Instr.-PS) zeigt aber für die ersten
         Vertices o0 = 0.51/0.0077 (16_16-Texcoords, fmt 25, ok). Klären: welche Vertices hat das Dreieck am Pixel
         (Index, vfetch-Adresse), stimmt der Index-Pfad / zweiter Stream / `VGT_INDX_OFFSET`?
       - Linux-Läufe: Test mit 2 Kernen bleibt ohne Renderer ~140 s nach Start stehen (s. unten).
0000000000. [ ] **Stand 04.12. ~22:30 – HIER WEITERMACHEN** (neue Sitzung, alles unter Linux geprüft):
       - **`src/ppc/ppc_overrides.h` fehlte im Repo** (`.gitignore` hatte `ppc/` → auch `src/ppc/` ignoriert). Neu
         geschrieben (indirekte Aufrufe über `WolfIndirectCall`), `.gitignore` auf `/ppc/` korrigiert. Ohne die Datei
         baute niemand außer dem alten Container.
       - **Grüne/gebänderte Welt, Hauptursache gefunden:** Feedback-Resolve 0E19F000 (64x32, destinfo 01004A01,
         **fmt 20 = k_DXT4_5**, Größe in 4x4-Blöcken à 16 Byte = 32 KB) wurde als 256x128 32-Bit-Texel (128 KB)
         zurückgeschrieben → 96 KB über das Pufferende **in die VT-Seitentabelle 0E1A7000** (liegt 32 KB dahinter).
         Jetzt: keine Rückschreibung für Block-Format-Ziele (D3D12 + Soft-Renderer). Ergebnis Soft-Renderer:
         Seitentabelle Stufe 0 hat 40960 Einträge (vorher fast leer). Welt ist trotzdem noch einfarbig →
         zweite Ursache offen (Pixel-Trace `WOLF_SOFT_PIXEL=800,450`, siehe unten).
         Beleg Format 20: Tiefen-Resolve 0D6C5000 (320x180 fmt 20) wird vom Spiel als **fmt 20 1280x720 tiled**
         abgetastet; Platz bis 0D7B5000 = 0xF0000 = 320x192 Blöcke x 16 Byte. Wie die GPU 32-Bit-Pixel in ein
         DXT4_5-Ziel schreibt und wie die CPU das Feedback liest, ist noch offen (Leser per gdb-rwatch auf alle
         drei Spiegel A/C/E, Skript-Idee: rwatch auf g_base+0xA/C/E0000000+0x0E19F040).
       - **D3D12-Prüfer für Linux** (`src/gpu/d3d12check/`, `WOLF_D3D12CHECK=1`, braucht `libvkd3d-dev`): der echte
         D3D12-Renderer läuft unter Linux gegen eine validierende D3D12-Attrappe (Lebensdauer, Zustände, Deskriptoren,
         Kopien, Allocator-Reset, Close-Fehler; GPU wird nur beim Warten fertig). Ergebnis: 12.600 Bilder /
         2,6 Mio. Draws im Zug, **0 Probleme** → das Device-removed bei Marco ist kein API-Fehler.
       - **Device removed:** DRED eingebaut (Breadcrumbs + Page-Fault im Log, `WOLF_NO_DRED=1` aus), Objektnamen für
         DRED, nach Geräteverlust wird nicht mehr gerendert (vorher Absturz im Present, sub_8331859C/VdSwap).
         Nächster Schritt: Marcos Log mit `D3D12 DRED:`-Zeilen auswerten.
       - **Texturen:** Änderungen jetzt exakt per Schattenkopie (kleine Texturen ab Start, z. B. Seitentabelle; große
         nach der ersten Änderung), nur geänderte 32x32-Block-Kacheln werden neu konvertiert/hochgeladen
         (`UploadTextureRegion`, `ConvertTextureRegion`). Linux-Prüfer: 1300–4500 ms → 0–26 ms pro 300 Bilder.
       - **CPU:** HTTP-Debugserver des Spiels (Port 8080) drehte einen ganzen Kern (select/accept ohne Warten) → jetzt
         mit Timeout/Sleep.
       - Linux-Headless-Läufe ohne Renderer bleiben bei ~140 s stehen (Render-Thread des Spiels wartet aktiv auf die
         GPU, CP leer, Konkurrenz um `g_dispatcherLock`, 2 Kerne im Container) – bei Marco nicht beobachtet, offen.
000000000. [ ] **Stand 04.12. ~21:00 (Commit ad35ed1, EXE an Marco) – HIER WEITERMACHEN:**
       - Device removed: WaitForFrame brach nach 2 s ab → Allocator-Reset/Freigabe während die GPU noch lief
         (INVALID_CALL). Jetzt unbegrenztes Warten mit Log „still waiting for the GPU“. Bei Marco prüfen.
       - Grün im Zug = VT-Seitentabelle Stufe 0 leer, Seiten werden nicht nachgeladen. Offene Frage: Format des
         Feedback-Resolves 0E19F000 (destinfo 01004A01, fmt 20, „64x32“). Achtung: Resolve skaliert jetzt bei
         Block-Formaten dw/dh ×4 (für den Tiefen-Resolve 320x180→1280x720 richtig), für den Feedback-Resolve
         (Quelle pitch 160) vermutlich falsch → evtl. nur bei src 4 skalieren. CPU-Seite: sub_82992E50 und
         sub_8298AA20 leeren den Puffer (memset sub_83259B90 auf obj+180, Größe (obj+176)<<7); den Leser
         (wer wertet das Feedback aus) noch per gdb finden: `rwatch` auf g_base+0xAE19F040 mit `ignore` (gdb-Skript
         /tmp/rwatch2.gdb, Symbol _ZN4wolf6g_baseE). Danach Format der Rückschreibung anpassen.
       - Soft-Renderer-Langlauf zum Prüfen, ob Seiten nachladen: Seitentabellen-Zähler im Log
         („page table 0E1A7000 non-zero texels per level“) über mehrere Bilder vergleichen.
       - Marco findet „Grafiktools“ (Debug-Layer) nicht in den optionalen Features.
00000000. [ ] **Marcos Test 04.12. 20:15 (Log 0ca774b1 + Video):** Intro läuft mit Ton (1–2 Aussetzer), im Zug
       wieder Farbbänder/grün, nach 146 s **Device removed (0x887A0005, Grund 0x887A0001 = INVALID_CALL)**,
       danach schwarz. Kurz davor „pipeline creation failed“ (Folge, nicht Ursache). Jetzt: Tiefen-Resolve in D3D12
       (Commit 8763bfe, Tiefenziele typeless, Kopie per Blit nach R32_FLOAT). **Nächster Schritt:** Marco soll mit
       D3D12-Debug-Layer starten (Windows „Optionale Features → Grafiktools“ installieren, dann WOLF_D3D12_DEBUG=1)
       → Log zeigt den ungültigen Aufruf. Frage DX11/Vulkan: Grün/Bänder sind keine API-Frage (Logik ist gleich).
0000000. [ ] **Stand 04.12. ~20:30 (Commit 095e8f7, EXE an Marco):** (a) **Umgekehrte Tiefe**: das Spiel setzt
       ZSCALE -1/ZOFFSET 1 mit GREATER-Test; wir hatten den Bereich sortiert → Himmel lag vor allem. Jetzt z in der
       Position gespiegelt → Welt-Geometrie (Masten, Oberleitung, Gleise, Landschaft) sichtbar. (b) **Mip-Stufen**
       (Xenos-Layout, gepackter Schwanz, lineare Zeilen auf 256 Byte) in D3D12 + Soft-Renderer; die VT-Seitentabelle
       0E1A7000 (512x512 RGB565, 7 Stufen) hat nur in den gröberen Stufen Einträge, Stufe 0 ist fast leer, bis
       Seiten nachgeladen werden. (c) Pixel-Trace zeigt: Oberflächen lesen Seitentabelle → 0 → physische Seite (0,0)
       = einheitliche türkise Fläche. Unter Linux headless gibt es kein Feedback (nur im Soft-Renderer-Bild), daher
       dort noch keine Seiten; unter Windows liest D3D12 das Feedback jetzt jedes Bild zurück → **bei Marco prüfen,
       ob Texturen nachladen**. Fehlend im Dump: `_vmtr.pages_minlod` (Fallback-Bild). Debug: WOLF_SOFT_PIXEL=x,y,
       WOLF_SOFT_DRAWLOG=1, WOLF_SOFT_VTRACE=<draw>.
000000. [ ] **Stand 04.12. abends (Commit 14dd7cf): Software-Renderer unter Linux** – `WOLF_SOFTFRAME=122:6`
       (+ Linux-Test-Rezept unten) rendert 6 Bilder auf der CPU (Mikrocode-Interpreter, gleiche Ziel-/Resolve-
       Logik wie D3D12) nach `build-linux/softframe/` (frameN.png + jeder Resolve als PNG, ~13 s/Bild).
       Ergebnisse: (1) Post-Processing jetzt korrekt (param_gen), (2) **Farbkurven-LUTs** (256x1, linear,
       Fetch sagt DXT4_5 bzw. 32_FLOAT) enthalten 8-Bit-Daten (Generator sub_828F8D60, Watchpoint per gdb) →
       in ParseTextureFetch umgedeutet (8888 16in32 / k_8), Ursache unklar; damit natürliche Farben statt
       Farbbändern. (3) Welt noch ohne richtige Texturen (grün/türkis), Himmel/Wolken korrekt. Verdacht:
       **Virtual Texturing**: a) Mip-Stufen fehlen (Seitentabelle hat 10 Mips, wir laden nur Mip 0),
       b) **Feedback-Rücklesen**: Szene schreibt VT-Feedback in MRT1 (EDRAM 1350) → Resolve 0D7B5000 →
       Verkleinerung → Resolve 0E19F000 64x32 (destinfo fmt 20) → CPU liest. Im Soft-Renderer werden
       Resolves jetzt in den Gastspeicher geschrieben (gekachelt, Endian aus RB_COPY_DEST_INFO); **D3D12
       schreibt kleine Resolves (≤512×512, RGBA8) jetzt über Readback-Puffer zurück** (eine Bildverzögerung, beim
       Wiederverwenden des Frame-Slots in BeginFrame/FlushWritebacks) – bei Marco prüfen, ob VT-Seiten nachladen. (4) Tiefen-Resolve
       (src 4, dest 0D6C5000, Maße in 4x4-Blöcken weil fmt 20) fehlt in D3D12 noch (Soft-Renderer hat ihn).
       Referenz: Video der Build-Version zeigt in c03p3 den Speisewagen innen (Tisch, Holz, warme Farben).
00000. [ ] **Stand 04.12. nachmittags (Commit 55e8cef, EXE an Marco):** Ursache der einfarbigen Welt gefunden
       (per `WOLF_FRAMEDUMP=125` unter Linux): ps_param_gen wird über **SQ_PROGRAM_CNTL Bit 18** eingeschaltet,
       Register = SQ_CONTEXT_MISC Bits 8–15. Wir hatten SQ_CONTEXT_MISC Bit 8 abgefragt → bei Register 0/6 aus →
       das Abschluss-Composite (Draw #286: Vollbild-Quad, liest Szene-Resolve 0D7B5000 mit `abs(r0)*c0.zw+c0.xy`)
       hat nur ein Texel gelesen. 28 von 49 param_gen-Draws pro Bild waren betroffen (alle Post-Passes).
       Außerdem: MSAA-Clears (4x, halbe Auflösung, pitch 640) werden jetzt ×2 skaliert; Übersetzer erzeugt
       gerade Code mit r0..rN-Variablen (81 von 82 Level-Shadern, nur Shader mit Schleifen behalten den
       pc-switch); Optimierung LEVEL1 für gerade Shader; Sampler-Tabellen-Überlauf → Submit; offene-Dateien-Limit
       angehoben (Windows hatte bei FileCache487 die 512 FILE*-Grenze erreicht → Shader-Cache errno 24 und
       vermutlich auch die Ladebildschirm-Musik, die unter Linux zu hören ist). **Zu prüfen bei Marco:**
       Welt sichtbar? Ton im Ladebildschirm? Cache-Dateien? FPS? Device removed (0x887A0005/0x887A0001 nach
       165 s im letzten Log) – Verdacht: extrem langsame alte switch-Shader (TDR).
       Shader-Prüfung offline: `clang++ -std=c++20 tools/shader_test.cpp src/gpu/xenos_shader.cpp -ldl` und
       `shader_test <dir mit .bin> /usr/local/lib/python3.13/dist-packages/slangpy/libslang-compiler.so.0.2026.12`
       (Shader mit `--dump-shaders` sammeln; alle 82 Level-Shader kompilieren).
0000. [ ] **Marcos Log 04.12. 01:47:** Shader-Kompilierung 3–4,6 s pro Shader (auch mit SKIP_OPTIMIZATION),
       Pipeline-Erstellung ~2 s → bis zu 44 s Stillstand. Außerdem wurden die Spiel-Shader **nie in den
       Cache geschrieben** (in wolfdata/shadercache lagen nur 5 Dateien aus dem ersten Start). Jetzt:
       Shader + Pipelines werden auf 1–3 Hintergrund-Threads gebaut, Draws bis dahin übersprungen;
       Cache-Dateien mit _wfopen geschrieben (Fehler wird geloggt). Welt im Level ist einfarbig grün
       (HUD korrekt) – nächster Renderer-Fehler. Ton: WASAPI startet, aber 0 Frames mit Ton (auch im
       Ladebildschirm, unter Linux dort Pegel 0,8) – prüfen.
000. [ ] **Ruckler/Stillstand im Level unter Windows** (Marcos Log 04.12. 01:39, noch mit Zwischen-EXE): Level
       läuft, HUD sichtbar, Welt schwarz/dunkelgrün; Spiel stand 8–32 s am Stück („idSessionLocal::Pump was not
       called“), unter Linux ohne Renderer dagegen 60 FPS → Renderer ist der Flaschenhals. Verdacht:
       D3DCompile der langen übersetzten Shader (30 neue Shader im Level). Jetzt D3DCOMPILE_SKIP_OPTIMIZATION,
       Zeitmessung („compiling … took“, „slow frame … ms“, „ms compiling shaders / creating pipelines /
       converting textures“). Beim zweiten Start kommen die Shader aus wolfdata/shadercache.
00. [ ] **XMA-Dekodierung für Ton im Level** – Analyse 04.12. nachmittags: Das Spiel importiert nur
       XMACreateContext/XMAReleaseContext und spricht die XMA-Hardware selbst an: es liest die
       Kontext-Array-Adresse aus Register 0x600 (0x7FEA1800, lwbrx, sub_830C6B80 → 0x83806768) und schreibt
       Kick (0x650.., 0x7FEA1940), Lock (0x690.., 0x7FEA1A40) und Clear (0x6A0.., 0x7FEA1A80) per
       `stwbrx` (PPC_MM_STORE_U32, bit = Kontextindex = (ptr - array) >> 6). Unser XMACreateContext liefert
       einzelne Blöcke und Register 0x600 ist 0 → Indizes stimmen nicht. Plan: 320×64-Byte-Array im
       physischen Speicher, Register 0x600 setzen, PPC_MM_STORE_U32 in src/ppc/ppc_overrides.h auf einen
       MMIO-Handler legen (nur 13 Stellen im Spiel), Kontexte beim Kick und im Audio-Takt abarbeiten,
       2-KB-Pakete mit FFmpeg-xma2 dekodieren (16-Bit-BE-PCM in den Ausgabering, 256-Byte-Blöcke).
       FFmpeg (LGPL) sollte per Skript minimal gebaut werden (nur xma1/xma2, statisch, Linux + MinGW);
       **dieser Build-Schritt wurde in der Sitzung vom Sicherheitssystem blockiert** – erst mit Marco klären.
       Alter Stand: Im Ladebildschirm kommt Ton aus XAudio (ohne XMA, Spitzenpegel
       bis 0,8), im Level legt das Spiel 34–46 XMA-Kontexte an (XMACreateContext) und alles bleibt still.
       Nötig: XMA-Register im MMIO-Fenster (0x7FEA0000, Kick/Clear/Disable) pollen, Kontexte
       (64 Byte in physischem Speicher) lesen, XMA2-Pakete dekodieren (FFmpeg xma2/wmapro, LGPL) und
       PCM in den Ausgabepuffer schreiben. Tonausgabe selbst (WASAPI, 6→2 Kanäle) ist fertig.
01. [ ] Mip-Stufen hochladen (Virtual-Texture-Seitentabelle `_vmtrpagetable` hat 10 Mips, RGB565).
       Textur-Zählung im Level (WOLF_TEX_CENSUS=1): nur Formate 2, 4, 6, 18, 20, 36 – alle unterstützt.
02. [ ] Linux-Test-Rezept: `WOLF_AUTOPAD="30:start 34:a 104:a" projectwolf --headless --args "+wait 2400 +devmap game/wolf/c03/c03p3"`
       (Start im Titelbild, A für den Profil-Dialog, `wait` verzögert devmap bis ein Benutzer angemeldet ist,
       A bei 104 s schließt den Ladebildschirm). Mit gdb `thread apply all bt` findet man Hänger.
0a. [ ] **Konsolen-Injektion geht noch nicht** (F5, Overlay-Konsole, Map-Loader): Das Spiel holt die
       Keystrokes ab (WOLF_TRACE_KEYS=1 zeigt sie), reagiert aber nicht – VK_OEM_3 öffnet die Konsole
       offenbar nicht. Tastatur-Ring: Objekt 0x836DA2B8 (vtable 0x822798B8), Thread-Funktion sub_829E59F8
       ruft XInputGetKeystroke(255, 2, …) über sub_83091238. Nächster Schritt: den Verbraucher des Rings
       finden und die VK→idKey-Tabelle bzw. die Konsolentaste herauslesen. Test im Container:
       `WOLF_TRACE_KEYS=1 WOLF_AUTOCMD="45:devmap game/wolf/c03/c03p3" projectwolf --headless ...`
       Level laden geht über das Dev-Menü (Tab+P, Pfeiltasten, Enter).
0b. [ ] **Nach dem Laden von c03p3 (über das Dev-Menü) stand das Spiel bei Marco fast still** (0–0,2 FPS ab
       ~2 s nach „12.1 seconds to load game/wolf/c03/c03p3“ und dem Autosave). Unklar, ob durch den
       F1-Klick-Deadlock (behoben 04.12.) oder echt (Renderer zu langsam im Level / Autosave wartet).
       Linux-Test mit `--args "+devmap …"` geht nicht: „A user must be signed in to launch a map on the 360“.
0. [ ] **Overlay-EXE vom 04.12. auf Marcos PC prüfen**: F1 öffnen, Maus/Tastatur im Overlay, Karte über
       Map-Loader/F5 laden (`devmap game/wolf/c03/c03p3`), Konsole schickt Befehle, Log zeigt `[Spiel]`-Zeilen.
       Danach: Bild der Karte c03p3 ansehen → nächste Renderer-Fehler.

### Tastenbelegung (Stand 04.12.2026)
| Taste | Funktion |
| --- | --- |
| F1 | Debug-Overlay ein/aus (dann gehen Maus + Tastatur ans Overlay, Controller weiter ans Spiel) |
| F5 | ausgewählte Karte laden (`devmap`, Standard `game/wolf/c03/c03p3`) |
| ^ (Scancode 0x29) | Spielkonsole (VK_OEM_3), Escape schließt den Tipp-Modus |
| Tab + P | Dev-Menü im Titelbild (Back halten + Start) |
| Pfeiltasten | Steuerkreuz (Menüs, Dev-Menü) |
| W A S D / I J K L | linker / rechter Stick |
| Enter/Leertaste A, Esc B, E X, R Y, Q LB, F RB, Z/Bild↑ LT, X/Bild↓ RT, Shift/C Stick-Klick | |

### Overlay-Aufbau (`src/gpu/overlay.cpp`)
- ImGui v1.92.9b per FetchContent (git-Tag, ohne git: Release-Archiv). Offline/Container:
  `-DFETCHCONTENT_SOURCE_DIR_IMGUI=/home/claude/imgui-src`.
- Threads: Fensterprozedur (Hauptthread) und Present (GPU-Thread) nehmen beide `s_lock`;
  ImGui-Win32-Handler läuft so auf dem Fensterthread, NewFrame/Render im Present nach dem Blit.
- 64 Deskriptoren hinter den Frame-Bereichen des Shader-visible-Heaps gehören ImGui.
- Konsole/Map-Loader tippen Befehle per Keystroke-Injektion (`InputSendConsoleCommand`) in die Spielkonsole.
- Kartenliste: Suche nach `maps/<pfad>.entities` in `base\*.resources` (Dump enthält nur `box` und
  `game/wolf/c03/c03p3`; devmap braucht den langen Pfad).
- Backbuffer folgt der Fenstergröße, Bild 16:9 mit Rändern (vorher 1280×720 oben links).
- `+logFile 2`: `qconsole.log` des Spiels wird in unser Log gespiegelt (`[Spiel] `, Wiederholungen zusammengefasst).
- Der rote Zähler „NumWarningsTotal“ zählt Spiel-Warnungen: Dev-Menü-Kartenliste verweist auf Karten,
  die im Dump fehlen („…proc was not in the cache table“), fehlende Decls, `_vmtr.pages_minlod`.
  Kein Fehler von uns; `con_drawWarnings 0` blendet ihn aus.

1. [ ] **Renderer v1 auf Marcos PC testen** (`build.bat`, dann `projectwolf.exe`): Log auf
       `D3D12 renderer ready`, `D3D12: render target …`, `Shader compile failed`, `pipeline creation failed`
       und die Statistik `D3D12: frame N, … draws, … skipped` prüfen. Fehlgeschlagene Shader landen als
       `wolfdata/shadercache/*.failed.hlsl`. Mit `WOLF_D3D12_DEBUG=1` läuft die D3D12-Debug-Schicht.
       `--no-d3d12` schaltet auf die alte Statusanzeige zurück.
   Aufbau v1 (`src/gpu/renderer_d3d12.cpp`):
       - Root Signature: b0 VS-Konstanten, b0 PS-Konstanten, b1 Bool/Loop, b2 Fetch-Konstanten, b3 System
         (NDC-Skalierung, Index-Offset, Texturgrößen), Tabelle t0–t96 (t0 = 512-MB-Spiegel des physischen
         Speichers als ByteAddressBuffer für Vertex-Fetch, t1+ 2D, t33+ 3D, t65+ Cube), Sampler s0–s31
       - Render Targets pro (EDRAM-Basis, Format), Größe aus Pitch + Scissor; Tiefe D24S8
       - Texturen: nur oberste Mip-Stufe, untiled + konvertiert auf der CPU, Cache nach Fetch-Konstante
         (Achtung: Inhalt wird nicht neu geladen, wenn das Spiel die Daten an gleicher Adresse ändert)
       - `RB_MODECONTROL == 6` → Resolve: Kopie des RT in eine Textur, Schlüssel = Zieladresse;
         Clears über `RB_COPY_CONTROL` Bit 8/9
       - VdSwap → Blit der Frontbuffer-Textur (oder letztes RT) in den 1280×720-Backbuffer
       - Rect-Lists über Geometry Shader, Fans/Quads werden zu Dreieckslisten umgebaut
   Offen danach: Mip-Stufen, 3D-Texturen, Stencil, EDRAM-Aliasing, Resolve-Rechteck/Offsets,
       Gamma/Formate, Textur-Neuladen bei Änderungen (Megatexture).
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
- XEX-Basic-Compression: die Blöcke ergeben 0x1828000 Bytes, das Image ist 0x1830000 groß → Puffer auf
  volle Größe anlegen (sonst Absturz unter Windows direkt nach „Loaded …Tungsten.xex“). Für weitere
  Speicherfehler: Linux-Build mit `-DWOLF_ASAN=ON` (nur Laufzeit instrumentiert), 100-s-Lauf war sauber.
- Erster Windows-Test (04.12.2026): D3D12 läuft, 35–56 FPS, 0 übersprungene Draws, 11 Shader, 13 PSOs.
- Dev-Menü (laut Hidden Palace): im Titelbild Back halten + Start (Tastatur: Tab halten + P), Warnung
  „corrupt profile“ mit A (Enter) wegklicken; Level nur über das Dev-Menü starten (Neues Spiel → Titelbild).
- Konsole: USB-Tastatur → bei uns Taste links neben 1 (Scancode 0x29 → VK_OEM_3 + '`'), `devGui 1`/`devGui 2`,
  `devmap c03p3`. `+com_allowConsole 1` wird immer auf die Kommandozeile gesetzt. Während die Konsole offen ist
  (Konsolentaste umschalten), steuert die Tastatur nicht das virtuelle Gamepad.
- Gelesene Pfade beim Start: `DEVKIT:\Tungsten\cmdline.txt`, `DEVKIT:\ZION-SAVES\base\*` (Overrides), dann `GAME:\base\*`.

## Windows-EXE im Container bauen (für Marco, nicht öffentlich)

Die EXE enthält den übersetzten Spielcode → **nie als öffentliches Release hochladen**, nur direkt an Marco schicken.
```
apt-get install mingw-w64-x86-64-dev g++-mingw-w64-x86-64-posix
cmake -S . -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-clang.cmake \
      -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG" \
      -DWOLF_HOST_RECOMP=build-linux/tools/XenonRecomp/XenonRecomp -DWOLF_XEX_PATH=/pfad/Tungsten.xex
ninja -C build-win -j2 projectwolf      # ~5 min für alles, danach Sekunden
```
Ergebnis: statische `projectwolf.exe` (~53 MB, braucht nur Windows-DLLs). Wine läuft im Container nicht.

## Test unter Linux (Container)

```
cmake -S . -B build-linux -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DWOLF_XEX_PATH=/pfad/Tungsten.xex
ninja -C build-linux projectwolf
./build-linux/projectwolf --game <dump-ordner> --data /tmp/wolfdata --headless [--trace]
```
Abstürze werden mit Gast-Adresse und `sub_XXXXXXXX`-Aufrufkette ins Log geschrieben.
