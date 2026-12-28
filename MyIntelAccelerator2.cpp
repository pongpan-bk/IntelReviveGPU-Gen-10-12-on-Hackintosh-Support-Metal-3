/*
 * MyIntelAccelerator2.cpp -- compile-time ABI scaffold only.
 *
 * The 17 vendor overrides are defined inline in MyIntelAccelerator2.hpp so
 * this translation unit emits no vtable and performs no IOKit registration.
 * Keeping them inline avoids requiring out-of-line definitions for the
 * reconstructed family's inherited virtuals, which live in the family kext
 * and are deliberately not linked into this scaffold.
 */
#include "MyIntelAccelerator2.hpp"

static_assert(sizeof(MyIntelAccelerator2) == sizeof(IOGraphicsAccelerator2),
              "MyIntelAccelerator2 must preserve the IOGraphicsAccelerator2 ABI size");
