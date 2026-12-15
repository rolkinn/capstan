// page_song_settings.h — Song Settings Page & Chromatic Tuner Subview UI & Input
#pragma once
#include "pages.h"

const PageOps &pageSongSettingsOps();

bool isSongTunerOpen();
void closeSongTuner();
void resetSongTunerUiState();
bool isSongInputFxOpen();
void closeSongInputFx();
bool isSongExportSpeedModalOpen();
void closeSongExportSpeedModal();
