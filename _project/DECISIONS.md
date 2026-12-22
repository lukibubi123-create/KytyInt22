# Gesicherte Entscheidungen und Testergebnisse

## Referenz und Prioritäten
- **U70 – `perf/rebar-upload-ring-u70`: bester getesteter Stand.** Nutzerfeedback: bisher mit Abstand beste Version; Frametimes stabilisieren sich, nur wenige Edge-Cases fallen noch auf etwa 30 FPS.
- U70 bleibt unverändert und ist Vergleichsbasis.
- Wichtigstes Ziel: lange Sicht / viele sichtbare Objekte. Danach Shatter-/Dissolve-Effekte; Fluid-Simulationen sind nachrangig.
- Stabile Frametimes und 1%-/10%-Lows priorisieren, nicht Peak-FPS.

## Relevante getestete Änderungen
- U60 Context-Hash-Caching: deutliche Verbesserung in schweren Szenen.
- U61 Vertex-Binding-Dedup: kleiner zusätzlicher Gewinn; bekannte kleine Bildartefakte waren bereits in früheren Releases beobachtet worden.
- U62 Index-Binding-Dedup: eher Peak-FPS, kein klarer Low-FPS-Gewinn.
- U63 Renderer-State-Dedup: kleine Bereinigung.
- U64 Command-Recording-Batching: Nutzerfeedback positiv; läuft gut.
- U65 Adaptive Descriptor Push: Regression in schwierigen Szenen; nicht weiterverfolgen.
- U66 GPU-indirekte Thread-Dimensionen: Ergebnis nicht eindeutig.
- U67 ReBAR-Readback-Pool: Fluid-Simulation wurde schlechter / Pool-Sättigung beobachtet.
- U68 Readback-Completion-Batching: kein klarer Gewinn.
- U69 Eager-Readback nach Host-DRAM: Fluid-Dips wurden weniger stark/lang.
- U70 ReBAR-Upload-Ring: bester getesteter Gesamtstand.
- U71 Value-aware Context/Resource Hash: keine klare Verbesserung in schwierigen Szenen.
- U72 Resource-Materialization Fast Path: lauffähig, nur geringe Unterschiede.
- U73 Binding-Hot-Memo: kein belegter Durchbruch.
- U74 Parallel Eager Publication: insgesamt ähnlich wie vorher; einzelne Szene besser.

## Nicht als bewiesen behandeln
- Niedrige CP-Wartezeit beweist nicht, dass Materialisierung der einzige Engpass ist.
- Hohe ReadMemory- und Materialization-Zeiten können ineinander verschachtelt sein; nicht einfach addieren.
- Spin-/Scheduler-Aktivität ist ein Ansatzpunkt, aber bisher kein Nachweis, dass Spin-Parking die Lösung ist.
- GPU-/PCIe-/VRAM-Bottleneck nicht allein aus bisherigen Telemetriedaten ableiten.

## Ausdrücklich vermeiden
- U65-Ansatz nicht erneut als Optimierung vorschlagen.
- Frame-Limiter nicht als Lösung aufbringen.
- Keine BAT-/Environment-Änderungen für die normale Messsteuerung.
- Keine Änderungen an bereits getesteten, unveränderlichen Checkpoints.
