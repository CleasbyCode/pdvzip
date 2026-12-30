#pragma once

#include "pdvzip.h"

// Validate entries without classifying the first file. Used by archive tests.
void validateArchiveEntryPaths(std::span<const Byte> archive_data);
