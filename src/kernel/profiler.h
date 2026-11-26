#pragma once

namespace Kernel {

// Profileur par echantillonnage (Windows uniquement).
// Active avec la variable d'environnement ORBIS_PROFILE=<secondes> :
// apres ce delai, affiche les modules / adresses ou le CPU passe son temps.
// Les offsets de orbis_emu.exe peuvent etre convertis en noms de fonctions
// avec `nm -C build/orbis_emu.exe` (ImageBase 0x140000000).
void start_sampling_profiler_if_requested();

} // namespace Kernel
