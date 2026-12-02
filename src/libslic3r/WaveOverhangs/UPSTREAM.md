# Native WaveOverhangs provenance

Source: https://github.com/dennisklappe/OrcaSlicer-WaveOverhangs (AGPLv3 or later).

- Andersons: `0e44f2bcef5e38c84607f3c955a03629342cdc32` (`main`), `src/libslic3r/WaveOverhangs`.
- Kaiser LaSO: `6da48a141534caeecb1f79ab9f16012b8d126f6a` (`feat/kaiser-seam-closest-point`), same directory. Select it with the `ionian_wave_algorithm` process setting; Andersons is the default.

Port adaptations: convert between the host's Polyline3 extrusion storage and the upstream algorithms' XY geometry, and omit the upstream extrusion flag until the native export pipeline is ported. Kaiser uses a separate namespace so the branch-specific parameter structure is not confused with the main-branch Andersons structure.
