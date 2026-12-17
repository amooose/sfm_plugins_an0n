#pragma once

// movie export: the sound is written to the .wav in big pieces instead of opening the file for every frame (Opt::fastExport)
bool InstallMovieSound();
void RefreshMovieSoundHooks();
