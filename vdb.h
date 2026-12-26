/*
 *  Sparse volumes in OpenVDB files: smoke, clouds, fire and implicit surfaces.
 *  vdb_read.c reads the file, vdb_draw.c draws it as one picture. C library and
 *  zlib only.
 */
#ifndef VDB_H
#define VDB_H

#include <stddef.h>

enum
{
	VDB_OK = 0,
	VDB_ERR_MEMORY = -1,
	VDB_ERR_FORMAT = -2,       /* not such a file */
	VDB_ERR_VERSION = -3,      /* older than 2013 */
	VDB_ERR_DAMAGED = -4,
	VDB_ERR_TYPE = -5,         /* no grid that can be drawn */
	VDB_ERR_EMPTY = -6,
	VDB_ERR_CODEC = -7         /* compressed in a way that is not read */
};

typedef enum
{
	VDB_FOG,                   /* a density */
	VDB_SURFACE,               /* a signed distance, negative inside */
	VDB_CELLS                  /* only which voxels are there: points, masks */
} VdbKind;

/* Where a grid is in the file, and what it says of itself. */
typedef struct
{
	char name[64], type[96], what[32];     /* what: the class of the grid */
	size_t at, end;                        /* end: 0 when it is not known */
	int half;
	int z_up;                              /* made by a program where up is z */
} VdbGrid;

typedef struct
{
	const unsigned char *data;
	size_t size;
	unsigned int version, compression;
	int seekable;
	VdbGrid *grid;
	int ngrid;
	int z_up;
} VdbFile;

/* A grid turned into a full box of cells, each the mean of step^3 voxels. */
typedef struct
{
	VdbKind kind;
	int n[3], step;
	float *v;                  /* x slowest, z fastest */
	float background;
	double to_world[4][3];     /* of the axes of a cell, then of the corner of the box */
	double voxel;              /* the size of a voxel in the world */
} VdbVolume;

int vdb_open(VdbFile *f, const unsigned char *data, size_t size);
void vdb_close(VdbFile *f);

/* The type of a grid is one that vdb_load reads. */
int vdb_can_load(const VdbGrid *g);

/* Reads a grid into at most max_cells cells. */
int vdb_load(const VdbFile *f, const VdbGrid *g, VdbKind kind, size_t max_cells, VdbVolume *out);
void vdb_free(VdbVolume *v);

/* What to show of the file, all grids considered: fire may be NULL. */
int vdb_choose(const VdbFile *f, const VdbGrid **shape, VdbKind *kind, const VdbGrid **fire);

typedef struct VdbPicture VdbPicture;
/* Loads what is to be shown and gives the size of the picture. */
int vdb_prepare(const unsigned char *data, size_t size, VdbPicture **p, unsigned int *width, unsigned int *height);
/* Draws it, red, green and blue, 8 bits each, without padding. */
int vdb_draw(VdbPicture *p, unsigned char *rgb);
void vdb_release(VdbPicture *p);

#endif
