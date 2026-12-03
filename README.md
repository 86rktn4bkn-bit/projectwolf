# projectwolf

Nativer PC-Port des **Wolfenstein: The New Order** Xbox-360-Prototyps vom 23. Februar 2013
(Hidden Palace, Build „Tungsten“, Kapitel c03p3).

Der PowerPC-Code aus `Tungsten.xex` wird beim Bauen mit einem angepassten
[XenonRecomp](https://github.com/hedge-dev/XenonRecomp) in C++ übersetzt und mit einer eigenen
Laufzeitumgebung (Xbox-Kernel-Ersatz, Dateisystem, Threads, GPU-Frontend) zu einer
Windows-EXE gebaut.

> **Dieses Repository enthält keine Spieldaten und keinen Spielcode.** Der Code wird lokal aus
> deiner eigenen `Tungsten.xex` erzeugt und bleibt im Ordner `build/` auf deinem PC.

## Bauen (Windows)

1. **Visual Studio Build Tools 2026** installieren, dabei auswählen:
   - Arbeitsauslastung **„Desktopentwicklung mit C++“**
   - unter „Einzelne Komponenten“: **„C++-Clang-Compiler für Windows“** und **„C++-CMake-Tools für Windows“**
2. Repository herunterladen (`git clone` oder „Code → Download ZIP“).
3. `build.bat` doppelklicken. Liegt der Dump woanders als im Downloads-Ordner:
   `build.bat "D:\Pfad\zu\Tungsten.xex"`
4. Die fertige Datei liegt in `build\projectwolf.exe`.

Der erste Build dauert 10–30 Minuten (≈ 75.000 übersetzte Funktionen).

## Starten

Beim ersten Start fragt `projectwolf.exe` nach dem Ordner, in dem `Tungsten.xex` liegt
(der Ordner mit `base\` und `virtualtextures\`). Der Pfad wird in `projectwolf.ini` gespeichert.

Optionen:

| Option | Bedeutung |
| --- | --- |
| `--game <Ordner>` | Spielordner direkt angeben |
| `--data <Ordner>` | Ordner für Spielstände/Caches (Standard: `wolfdata` neben der EXE) |
| `--args "<Befehle>"` | zusätzliche Engine-Kommandozeile, z. B. `--args "+devmap c03p3"` |
| `--headless` | ohne Fenster laufen (Test) |
| `--trace` | ausführliches Log |

Das Log steht in `projectwolf.log` neben der EXE. Schreibzugriffe des Spiels auf den Spielordner
landen in `wolfdata\game_overlay`, der Dump selbst wird nie verändert.

### Tastatur (solange kein Controller angeschlossen ist)

| Taste | Xbox-Controller |
| --- | --- |
| W A S D | linker Stick |
| Pfeiltasten | rechter Stick |
| Enter / Leertaste | A |
| Esc | B |
| E / R | X / Y |
| Tab / P | Back / Start |
| Q / F | LB / RB |
| Z / X | LT / RT |
| I J K L | Steuerkreuz |

Ein Xbox-Controller (XInput) funktioniert direkt.

## Stand

Siehe [`docs/STATUS.md`](docs/STATUS.md).

## Aufbau

```
config/                 Recompiler-Konfiguration (nur Adressen)
thirdparty/XenonRecomp  angepasster Recompiler (MIT), u. a. Devkit-XEX-Entschlüsselung, ~60 zusätzliche Befehle
src/core                Speicher, Logging, Plattform
src/kernel              xboxkrnl/xam-Ersatz: Threads, Synchronisation, Dateien, Inhalte, Audio-Takt
src/gpu                 PM4-Command-Processor (Ringpuffer, Fences, Interrupts), Fenster
src/input               XInput + Tastatur
tools/                  Hilfsskripte (Sprungtabellen-Analyse)
```
