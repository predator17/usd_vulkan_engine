#pragma once

// Thin forwarding header preserving backward compatibility after moving POD volume
// data types into `usd/volume_data.hpp` (breaks the inverted `usd -> scene` dependency).
#include "usd/volume_data.hpp"
