# openvdb

This filter draws the sparse volumes of OpenVDB files (.vdb), the format of visual effects, as one picture: smoke and clouds, lit by a sun, fire from a grid of temperature, surfaces given as a distance (level sets), and grids of points or masks as the voxels they fill. The grids are chosen by their class and their name; large ones are drawn at a lower resolution. The point of view is fixed.

OpenVDB is the format in which visual effects programs (Houdini, Blender, Maya, EmberGen)
exchange what has no surface: a grid of voxels, of which only those that hold something
are stored. This filter reads it without the library of the same name.

## What is read

| | Read | Not read |
|---|---|---|
| Files | versions 220 (2013) to 225, with or without the places of the grids | NanoVDB (.nvdb) |
| Values | half, float, double, 32 and 64-bit integers, vectors (their length), booleans, masks, points | strings, other trees than two levels of nodes over the leaves |
| Compression | none, zip, Blosc with LZ4 or zlib, active values only, half precision | |
| Transforms | scale, translation, any affine one | the taper of a frustum: it is drawn straight |

- **What is shown**: a grid named `density`, `smoke`, `cloud`, `fog` or `soot`, else the first level
  set, else the first grid of numbers, else points. A grid named `temperature`, `flame`, `fire`,
  `heat`, `burn` or `fuel` gives light, along with the density if there is one. Colours and speeds are not used.
- **Exposure**: densities have no common unit, so the thickest parts are always made nearly opaque.
- **Points** are drawn as the voxels that they fill, not one by one.
- **The top** is +y, or +z for the files that say they come from Blender.
- **The point of view** cannot be chosen.
- **Large volumes** are averaged to 29 million cells, about 300 a side: 110 MB of memory
  besides the file, and up to 32 MB more for a fire.

## Checks

- 380 files of random grids, of 15 kinds and up to 7 forms of compression, were written with
  OpenVDB 13 and compared with it voxel by voxel: the same values to the rounding of 32-bit numbers.
- Four sample files of the OpenVDB project, of 2013, are read and drawn.
- 8,000 damaged files were read under AddressSanitizer without a fault.

## Requirements

[CMake](https://cmake.org/) is used as a build system. To install it, follow
[Debian build instructions](developing_in_debian.md).

[Emscripten SDK](https://emscripten.org/) is required for building
WebAssembly artifacts. To install it, follow the
[Download and Install](https://emscripten.org/docs/getting_started/downloads.html)
guide:

```bash
cd $OPT

# Get the emsdk repo.
git clone https://github.com/emscripten-core/emsdk.git

# Enter that directory.
cd emsdk

# Download and install the latest SDK tools.
./emsdk install latest

# Make the "latest" SDK "active" for the current user. (writes ~/.emscripten file)
./emsdk activate latest
```

## Building the accessor

```bash
# Setup EMSDK and other environment variables. In practice EMSDK is set to be
# $OPT/emsdk.
source $OPT/emsdk/emsdk_env.sh

# Assuming you are in the root level of the cloned repo :
emcmake cmake .
emmake make
```

Once built, you can use and distribute openvdb_1.wasm with your universal tags.

## Documentation

For more details, please visit our documentation at https://bevara.com/documentation/develop/.
