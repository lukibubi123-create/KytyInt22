# Kyty / AstroBot – aktueller Projektstand

Stand: 2026-12-22

## Aktueller Fokus
Materialisierungs-Engpass in weitläufigen Szenen untersuchen. Nicht parallel neue Optimierungen starten.

## Referenz
- **U70** `perf/rebar-upload-ring-u70` ist weiterhin die beste getestete Version.
- U70 ist ein unveränderlicher Vergleichsstand und darf nicht verändert werden.
- Hauptproblem: weitläufige Szenen mit vielen sichtbaren Objekten; stabile Frametimes und 1%/10%-Lows sind wichtiger als Spitzen-FPS.

## Aktuelle Messinstrumentierung
- Branch: `perf/materialization-wait-probe-u77`
- Letzter bekannter Commit: `08e038d23d374af2992ab36b057480520e475a3e`
- Änderung: CPU-/Wall-/Off-CPU-Zeit für Materialisierungsphasen; Aufnahme manuell im Spiel.
- Bedienung: Shift+F2 öffnet Detailed Overlay; F3 startet/stoppt Aufnahme; REC-Status erscheint im Overlay.
- Keine BAT- oder Environment-Variable-Änderung erforderlich.
- GitHub Actions Run #240: https://github.com/lukibubi123-create/KytyInt22/actions/runs/51148766106
- **Build-/Release-Status zuletzt nicht verifiziert** (Run war noch in Arbeit).

## Nächster Schritt
1. Run #240 kurz prüfen; bei Erfolg Release-DLL verifizieren und bereitstellen.
2. Im Opening des ersten Levels messen: Lade-/Anlaufphase und anschließende stabile Szene getrennt betrachten.
3. Erst anhand der Daten genau eine nächste Hypothese auswählen.

## Arbeitsregeln
- Ein Experiment / eine konkrete Frage zur Zeit.
- Vorher Messfrage und erwartete Unterscheidung festhalten.
- Keine Änderung am U70-Checkpoint.
- Keine Tests in diesem Build-Workflow; Testquellen bleiben im Repository.
- Builds bevorzugt einmalig über GitHub Actions; Build-Logs anschließend committen.
