# Offene Hypothesen

Nur Fragen, die mit einer konkreten Messung überprüft werden können. Noch keine davon ist als Ursache bestätigt.

## H1 – Materialisierung: CPU-Arbeit oder Warten?
- Frage: Verbringt der Materialisierungs-Thread seine Zeit tatsächlich rechnend, oder überwiegend off-CPU / wartend?
- Messung: U77 PrepPhases erfasst WALL, CPU und OFF (= max(0, WALL-CPU)) pro Phase/Subphase.
- Auswertung: Reads, SRT refresh, buffers, images, samplers sowie PS-/VS-Materialisierung getrennt ansehen.
- Wichtig: OFF-CPU ist nicht gleich Lock-Wait; es umfasst auch Scheduling und andere Nicht-CPU-Zeit.

## H2 – Ladephase vs. steady state
- Frage: Entsteht der auffällige Aufwand nur beim Laden/Anlaufen oder bleibt er in der stabilen Szene bestehen?
- Messung: Aufnahme im Opening des ersten Levels starten; Lade-/Anlaufphase und nachfolgende 30–60 Sekunden getrennt auswerten.

## H3 – ReadMemory als dominanter Teilpfad
- Frage: Ist ReadMemory in einer konkreten Phase tatsächlich limitierend oder steigt sein Anteil nur relativ, wenn andere Arbeit geringer ist?
- Messung: U77 Subphasenwerte gemeinsam mit Materialisierungs-Wall-/CPU-Zeit betrachten; verschachtelte Zeiten nicht addieren.

## Auswahlregel
Nach U77-Auswertung nur die stärkste, durch Daten gestützte Hypothese weiterverfolgen. Keine parallelen Optimierungen.
