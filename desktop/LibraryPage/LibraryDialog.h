#pragma once

#include "LibraryRegistry.h"

class QWidget;

bool editLibraryEntry(QWidget *parent, LibraryEntry &entry, bool creating, bool &makeDefault,
                      const DeviceProbe &probe, bool normalizeOnly = false);
