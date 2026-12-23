# ActionsLooney — *Looney Tunes: Back in Action* (SLES-51794)

Statische PS2-Rekompilierung für *Looney Tunes: Back in Action* (PS2 EU, `SLES-51794`, Boot-ELF `SLES_517.94`) auf Basis von [PS2Recomp](external/PS2Recomp).

> **Bring Your Own Game (BYOG):** Dieses Repository enthält keine urheberrechtlich geschützten Spieldateien (`*.iso`, `*.chd`, `SLES_517.94`, `assets/`, `dumps/`).

## Build & Start (Windows)

```bat
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
cmake --build build --target ltbia_recomp
build\ltbia_recomp.exe --input "D:\looney tunes\Looney Tunes - Back in Action (Europe) (En,Fr,De,Es,It).chd"
```

## Steuerungskonfiguration (Controller & Tastatur)

Die Eingaben werden über den emulierten IOP-SIO2-Controller (`SIO2MAN.IRX` / `PADMAN.IRX`) direkt an das Spiel weitergereicht. Tastatur und Gamepad (Slot 0) funktionieren gleichzeitig.

| PlayStation 2 | Tastatur | Gamepad (Slot 0) |
| :--- | :--- | :--- |
| **X (Cross / Bestätigen)** | `X` oder `Leertaste (Space)` | `A` / Cross (unten) |
| **Kreis (Circle / Zurück)** | `C` oder `Backspace` | `B` / Circle (rechts) |
| **Viereck (Square)** | `Z` oder `Numpad 0` | `X` / Square (links) |
| **Dreieck (Triangle)** | `V` oder `Numpad 1` | `Y` / Triangle (oben) |
| **Steuerkreuz (D-Pad)** | Pfeiltasten oder `W` / `A` / `S` / `D` | D-Pad |
| **Linker Analog-Stick** | — | Linker Stick |
| **Rechter Analog-Stick** | — | Rechter Stick |
| **L1 / R1** | `Q` / `E` | `LB` / `RB` |
| **L2 / R2** | `LShift` (`1`) / `RShift` (`3`) | `LT` / `RT` |
| **L3 / R3** | — | `L3` / `R3` (Stick-Klick) |
| **Start** | `Enter` | `Start` / Menu |
| **Select** | `Tab` | `Back` / View |
