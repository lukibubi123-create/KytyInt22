# Kyty-Projekt – Kurzprotokoll

Chronologisch, nur Änderungen und belastbare Testergebnisse.

- **U60** Context-Hash-Caching: deutlicher Gewinn in schweren Szenen.
- **U61** Vertex-Binding-Dedup: kleiner zusätzlicher Gewinn.
- **U62–U63** weitere State-Dedup-/Cache-Bereinigung: überwiegend kleine oder unklare Effekte.
- **U64** Command-Recording-Batching: Nutzerfeedback positiv.
- **U65** Adaptive Descriptor Push: Regression, verworfen.
- **U67–U69** Readback-Experimente: ReBAR-Readback problematisch; Eager-Readback in Host-DRAM verbesserte Fluid-Dips.
- **U70** ReBAR-Upload-Ring: bester getesteter Stand.
- **U71–U74** weitere Hashing-, Materialisierungs- und Parallel-Publishing-Versuche: keine klare Verbesserung der schwierigen Vista-Szenen.
- **U77** Materialisierungs-Wall-/CPU-/Off-CPU-Probe implementiert. F3-Aufnahme im Detailed Overlay vorgesehen.
- **2026-12-22** Dossier aus dem bisherigen Gespräch konsolidiert. Keine Produktivcode-Änderung.
