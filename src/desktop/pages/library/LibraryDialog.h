#pragma once

#include "libraries/LibraryRegistry.h"

class QWidget;

bool editLibraryEntry(QWidget *parent, LibraryEntry &entry, bool creating, bool &makeDefault,
                      const DeviceProbe &probe, bool normalizeOnly = false);
