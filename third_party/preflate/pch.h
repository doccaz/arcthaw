// Portable replacement for the Windows precompiled header that ships with the
// upstream sources. Only standard headers; the library sources are unmodified.
#ifndef PCH_H
#define PCH_H
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>
// The Windows headers the original pulled in provided these.
using std::min;
using std::max;
#define _ftelli64 ftello64
#define _fseeki64 fseeko64
#endif
