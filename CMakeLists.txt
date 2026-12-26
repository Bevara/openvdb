cmake_minimum_required(VERSION 3.7)
project(Filters)

include(filters.cmake)

add_definitions(-fpic)

SET(VDB_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/dec_openvdb.c
        ${CMAKE_CURRENT_SOURCE_DIR}/vdb_read.c
        ${CMAKE_CURRENT_SOURCE_DIR}/vdb_draw.c
)

# No third-party archive: the files are read in vdb_read.c. zlib (emscripten's
# port) inflates the grids that are not in Blosc.
SET(VDB_LIBS)

SET(VDB_INC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

add_filter(openvdb
        "${VDB_SRC}"
        "${VDB_LIBS}"
        []
        ""
        "${VDB_INC}"
        "-s USE_ZLIB=1 -lz"
        "1")
