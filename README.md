librw
=====

This library is supposed to be a re-implementation of RenderWare graphics,
or a good part of it anyway.

# Background

RenderWare is the game engine originally developed by Criterion.
Electronic Arts acquired Criterion in 2004, and in the years
that followed RenderWare was wound down as a licensed middleware
product. Studios that had built on it moved on — to in-house
engines such as Rockstar's RAGE, or to other middleware,
Unreal Engine most prominently.
It powered a generation of titles, including the original
Grand Theft Auto III, Vice City and San Andreas.
Rockstar later moved to its in-house RAGE engine (from GTA IV onward);
the 2021 Definitive Edition remasters of those games run on
Unreal Engine 4, not RenderWare.
librw reimplements the RenderWare Graphics part of the engine from scratch.

It is intended to be cross-platform in two senses:
support rendering on different platforms similar to RW;
supporting all file formats for all platforms at all times and provide
way to convert to all other platforms.

Supported file formats are DFF and TXD for PS2, D3D8, D3D9 and Xbox.
Not all pre-instanced PS2 DFFs are supported.
BSP is not supported at all.

For rendering we have D3D9 and OpenGL (GL3, including ES) backends,
and a PS2 backend.
The GL3 backend can use GLFW, SDL2 or SDL3 as its graphics library.

See [ARCHITECTURE.MD](ARCHITECTURE.MD) for an overview of how the
library is put together.

# Uses

librw can be used for rendering [GTA](https://github.com/gtamodding/re3).

# Building

Get premake5. Generate a config, e.g. with ``premake5 gmake``,
and look in the build directory.

Alternatively build with CMake, see [README.cmake](README.cmake).
