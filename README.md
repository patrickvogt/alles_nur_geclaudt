# ANG – Alles nur geclaudt

**Version 0.314**

Ein N64-ROM, das ein **echtes Game-Boy- oder Game-Boy-Color-Modul** über das **Transfer Pak** ausliest und auf dem Nintendo 64 spielt.

Das Transfer Pak war ursprünglich nur dafür gedacht, dass einzelne N64-Spiele (z. B. Pokémon Stadium) Daten von bestimmten Game-Boy-Spielen lesen. ANG nutzt es als Lesegerät für beliebige Module:

1. ANG findet das Transfer Pak an einem der vier Controller-Anschlüsse und liest den Header des Moduls.
2. Das komplette Spiel-ROM wird in den Arbeitsspeicher des N64 kopiert, ebenso der Spielstand (Batterie-RAM) und die Uhr (RTC) des Moduls.
3. Ein in ANG eingebauter Game-Boy-/Game-Boy-Color-Emulator spielt das Spiel. Der Spielstand kann zurück auf das echte Modul geschrieben werden.

## Funktionen

- Game Boy (DMG) und Game Boy Color, inklusive Double-Speed-Modus, VRAM-/WRAM-Bänken, HDMA und Farbpaletten
- Modultypen: ROM-only, MBC1, MBC2, MBC3 (mit Uhr), MBC5
- Ton: 4 Kanäle, 32 kHz Stereo
- Spielstand zurück aufs Modul schreiben, mit Prüfung, ob noch dasselbe Modul steckt, und Kontrolle durch erneutes Lesen
- 4 Farbpaletten für Game-Boy-Spiele, weicher oder scharfer Bildfilter, Turbo-Taste
- Läuft auf NTSC- und PAL-Konsolen mit demselben ROM

## Auf echter Hardware benutzen

**Benötigt:**
- Nintendo 64 (NTSC oder PAL)
- ein Flash-Modul für die N64, z. B. **EverDrive 64**, **SummerCart64** oder **64drive**
- ein **Transfer Pak** und ein Original-Controller
- ein Game-Boy- oder Game-Boy-Color-Modul
- für Spiele über 2 MiB (z. B. größere GBC-Spiele) zusätzlich das **Expansion Pak**

**Ablauf:**
1. `alles_nur_geclaudt.z64` auf die SD-Karte des Flash-Moduls kopieren.
2. Das Game-Boy-Modul ins Transfer Pak stecken und das Transfer Pak in einen Controller. Welcher Anschluss, ist egal; gesteuert wird mit Controller 1. Am besten alles **vor** dem Einschalten einstecken.
3. N64 einschalten und ANG im Menü des Flash-Moduls starten.
4. Das Hauptmenü zeigt, an welchem Anschluss das Transfer Pak gefunden wurde. **A** liest den Header (Spielname, Modultyp, Größe), **START** lädt das Spiel. Das Einlesen dauert je nach Größe einige Sekunden; das Modul dabei nicht bewegen.
5. Eine Prüfsummen-Warnung deutet meist auf Kontaktprobleme beim Lesen hin: abbrechen, Modulkontakte reinigen, neu versuchen. Mit „Start anyway“ geht es trotzdem weiter.

**Wichtig:** Spielstände werden **nur** über den Menüpunkt **„Save to cartridge“** im Pausenmenü auf das Modul geschrieben. Vor dem Ausschalten speichern! Den ersten Test am besten mit einem Modul machen, dessen Spielstand nicht wichtig ist.

### Tasten

| N64                       | Game Boy           |
|---------------------------|--------------------|
| Steuerkreuz / Analogstick | Steuerkreuz        |
| A / C-unten               | A                  |
| B / C-links               | B                  |
| START                     | START              |
| Z / C-oben                | SELECT             |
| L                         | Pausenmenü         |
| R (halten)                | Turbo / Vorspulen  |

Pausenmenü: Resume, Save to cartridge, Reset, Palette, Filter, Main menu.

### In einem Emulator testen

Getestet mit **ares** (ab v148). Dort unter *Nintendo 64 → Controller Port 1 → Pak → Transfer Pak* ein Game-Boy-ROM als Modul einstecken, und zwar **nachdem** das N64-ROM geladen wurde (beim Laden setzt ares das Pak zurück). Tasten unter *Settings → Input → Virtual Gamepads* belegen.

Project64 zeigt mit libdragon gebaute ROMs grundsätzlich nicht an und meldet nur „Unknown memory action“.

## Bauen

```sh
./build.sh
```

Das erzeugt `alles_nur_geclaudt.z64`. Beim ersten Aufruf lädt das Skript automatisch:
- die N64-GCC-Toolchain (fertig gebaute Version des libdragon-Projekts, ca. 100 MB)
- **libdragon** in der getesteten Version (Commit in `build.sh` festgelegt), die anschließend gebaut wird

Nichts davon wird systemweit installiert, alles landet in `deps/`. Der erste Bau dauert einige Minuten, danach wenige Sekunden.

**Wo gebaut wird:**
- **Windows / macOS:** mit **Docker** (Docker Desktop muss laufen). Unter Windows `build.sh` in Git Bash oder WSL starten. Die Abhängigkeiten liegen dann im Docker-Volume `ang-deps`.
- **Linux (x86_64):** direkt, wenn `git curl make gcc tar libpng-dev` installiert sind, sonst ebenfalls über Docker.
- Mit `--docker` oder `--local` lässt sich die Wahl erzwingen. Ist `N64_INST` auf eine vorhandene libdragon-Installation gesetzt, wird diese benutzt.

**Weitere Befehle:**

| Befehl                  | Wirkung |
|-------------------------|---------|
| `./build.sh native`     | PC-Testprogramm für den Emulatorkern bauen (`build/native/ang_native <rom.gb> [frames] [out.ppm]`), braucht nur einen C-Compiler |
| `./build.sh sim`        | VR4300-Leistungssimulator bauen (siehe unten) |
| `./build.sh deps`       | nur Toolchain und libdragon holen |
| `./build.sh clean`      | Build-Ausgabe löschen |
| `./build.sh distclean`  | zusätzlich die heruntergeladenen Abhängigkeiten löschen |

Umgebungsvariablen: `N64_INST`, `DEPS_DIR`, `LIBDRAGON_REF` (andere libdragon-Version), `JOBS`.

## Projektaufbau

```
src/main.c       Menüs, Transfer-Pak-Erkennung, Bild/Ton-Ausgabe, Bildrate
src/cart.c/.h    Lesen und Schreiben des Moduls über das Transfer Pak (ROM, RAM, RTC)
src/gb.c/.h      Game-Boy-/GBC-Emulator (CPU, Grafik, Ton, Timer, MBCs)
test/native.c    PC-Testprogramm für den Emulatorkern (z. B. mit den Blargg-Test-ROMs)
sim/             VR4300-Simulator zur Abschätzung der Geschwindigkeit auf der N64
docker/          Build-Umgebung (nur Systempakete)
build.sh         Build-Skript
```

## Geschwindigkeit

Der N64-Prozessor (93,75 MHz) ist für einen Game-Boy-Emulator knapp. Der Emulatorkern ist deshalb auf die Caches der N64 hin optimiert. `sim/` enthält einen Simulator des VR4300 (Befehls- und Datencache, Pipeline-Stalls), der den mit dem N64-Compiler übersetzten Emulatorkern ausführt. Geschätzt, bei mittlerer Annahme für die Speicherlatenz:

| Szenario                                     | Spieltempo | angezeigte Bilder/s |
|----------------------------------------------|-----------:|--------------------:|
| Spiel, CPU 30 % ausgelastet, einfache Grafik | 100 %      | 60                  |
| Spiel, CPU 50 %, viel Grafik                 | 100 %      | ~50                 |
| GBC-Spiel, CPU 50 %, viel Grafik             | 100 %      | ~39                 |
| CPU-Dauerlast (Testprogramm)                 | 100 %      | ~24                 |
| GBC Double Speed, CPU 50 %                   | ~95 %      | ~14                 |

Wird es knapp, lässt ANG die Darstellung einzelner Bilder aus; Spiellogik und Ton laufen in Originalgeschwindigkeit weiter. Auf PAL-Fernsehern (50 Hz) fällt dadurch ohnehin etwa jedes sechste Bild weg.

Messen (unter Linux oder in Docker, braucht Node.js):
```sh
./build.sh sim
node sim/measure.js build/sim/vr4300sim build/sim/bench.bin cpu_instrs.gb
```

## Grenzen

- Die Modul-Uhr (RTC) wird gelesen, aber nicht zurückgeschrieben.
- Kein Link-Kabel, keine Kamera, kein Rumble oder Infrarot im Modul.
- Timing auf Befehlsebene, nicht zyklengenau: Die allermeisten Spiele laufen, einzelne Demos und Grafikeffekte nicht.
- Auf echter Hardware noch nicht getestet; getestet in ares und mit den Blargg-Test-ROMs (CPU-Befehle, Befehls-Timing, HALT-Fehler, Großteil der Tontests).
