/*
 *  The reader of OpenVDB files: see vdb.h. Written after the description that
 *  the sources of OpenVDB give of their files, versions 220 to 225.
 *
 *  A grid is a tree: a root, two levels of nodes of 32^3 and 16^3 children, and
 *  leaves of 8^3 voxels. A child is another node, or a "tile", one value for all
 *  that it covers. The file holds the whole of the tree first, then the voxels
 *  of the leaves in the same order.
 */
#include "vdb.h"
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

typedef uint8_t u8;
typedef uint32_t u32;

enum { PACK_ZIP = 1, PACK_ACTIVE = 2, PACK_BLOSC = 4 };

typedef struct
{
	const u8 *p, *end;
	int err;
} In;

static const u8 *take(In *in, size_t n)
{
	const u8 *p = in->p;
	if (in->err || (size_t)(in->end - p) < n)
	{
		if (!in->err)
			in->err = VDB_ERR_DAMAGED;
		return NULL;
	}
	in->p += n;
	return p;
}

static u32 rd32(const u8 *p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static uint64_t rd64(const u8 *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static double rdd(const u8 *p) { uint64_t v = rd64(p); double d; memcpy(&d, &v, 8); return d; }
static float rdf(const u8 *p) { u32 v = rd32(p); float f; memcpy(&f, &v, 4); return f; }

static u32 get32(In *in)
{
	const u8 *p = take(in, 4);
	return p ? rd32(p) : 0;
}

static uint64_t get64(In *in)
{
	const u8 *p = take(in, 8);
	return p ? rd64(p) : 0;
}

static double cube_root(double v) { return v > 0 ? pow(v, 1.0 / 3) : 0; }

/* A string, cut to what the buffer holds. */
static void get_string(In *in, char *out, size_t room)
{
	u32 n = get32(in);
	const u8 *p = take(in, n);
	size_t k = n < room ? n : room - 1;
	if (p)
		memcpy(out, p, k);
	out[p ? k : 0] = 0;
}

static float from_half(u32 h)
{
	u32 e = h >> 10 & 31, m = h & 1023;
	float v = e == 31 ? NAN : e ? (float)ldexp(m | 1024, (int)e - 25) : (float)ldexp(m, -24);
	return h & 0x8000 ? -v : v;
}

/* ----------------------------------------------------------- compression */

/* A block of LZ4. */
static int lz4(const u8 *p, size_t n, u8 *out, size_t want)
{
	const u8 *end = p + n;
	u8 *o = out, *oend = out + want;
	while (p < end)
	{
		u32 token = *p++;
		size_t len = token >> 4, back;
		if (len == 15)
		{
			u32 more;
			do
			{
				if (p >= end)
					return 0;
				more = *p++;
				len += more;
			} while (more == 255);
		}
		if (len > (size_t)(end - p) || len > (size_t)(oend - o))
			return 0;
		memcpy(o, p, len);
		o += len;
		p += len;
		if (p == end)
			break;
		if (end - p < 2)
			return 0;
		back = p[0] | (size_t)p[1] << 8;
		p += 2;
		len = (token & 15) + 4;
		if (len == 19)
		{
			u32 more;
			do
			{
				if (p >= end)
					return 0;
				more = *p++;
				len += more;
			} while (more == 255);
		}
		if (!back || back > (size_t)(o - out) || len > (size_t)(oend - o))
			return 0;
		while (len--)
		{
			*o = *(o - back);
			o++;
		}
	}
	return o == oend;
}

static int inflate_to(const u8 *p, size_t n, u8 *out, size_t want)
{
	uLongf got = (uLongf)want;
	return uncompress(out, &got, p, (uLong)n) == Z_OK && got == want;
}

/* A chunk of Blosc 1: blocks whose bytes may have been put together by rank,
 * the first of each value, then the second... */
static int blosc(const u8 *p, size_t n, u8 *out, size_t want)
{
	u32 flags, unit, block, codec, i;
	size_t blocks;
	u8 *mixed;
	int err = VDB_OK;
	if (n < 16)
		return VDB_ERR_DAMAGED;
	flags = p[2];
	unit = p[3] ? p[3] : 1;
	block = rd32(p + 8);
	codec = flags >> 5;
	if (rd32(p + 4) != want || rd32(p + 12) > n)
		return VDB_ERR_DAMAGED;
	n = rd32(p + 12);
	if (flags & 2)
	{
		if (n < 16 || n - 16 != want)
			return VDB_ERR_DAMAGED;
		memcpy(out, p + 16, want);
		return VDB_OK;
	}
	if (!block || block > INT_MAX || (codec != 1 && codec != 3) || flags & 4)
		return !block || block > INT_MAX ? VDB_ERR_DAMAGED : VDB_ERR_CODEC;
	blocks = (want + block - 1) / block;
	if (n < 16 || blocks > (n - 16) / 4)
		return VDB_ERR_DAMAGED;
	mixed = malloc(block < want ? block : want ? want : 1);
	if (!mixed)
		return VDB_ERR_MEMORY;
	for (i = 0; i < blocks && err == VDB_OK; i++)
	{
		size_t at = rd32(p + 16 + 4 * i), from = (size_t)i * block, size = want - from < block ? want - from : block;
		int shuffled = flags & 1 && unit > 1;
		u32 parts = !(flags & 16) && unit <= 16 && block / unit >= 128 && size == block ? unit : 1, k;
		size_t one = size / parts;
		u8 *to = shuffled ? mixed : out + from;
		if (one * parts != size)
			err = VDB_ERR_DAMAGED;
		for (k = 0; k < parts && err == VDB_OK; k++)
		{
			size_t len;
			if (at > n || n - at < 4)
			{
				err = VDB_ERR_DAMAGED;
				break;
			}
			len = rd32(p + at);
			at += 4;
			if (len > n - at)
				err = VDB_ERR_DAMAGED;
			else if (len == one)
				memcpy(to + k * one, p + at, one);
			else if (!(codec == 1 ? lz4(p + at, len, to + k * one, one) : inflate_to(p + at, len, to + k * one, one)))
				err = VDB_ERR_DAMAGED;
			at += len;
		}
		if (err == VDB_OK && shuffled)
		{
			size_t values = size / unit, a, b;
			for (b = 0; b < unit; b++)
				for (a = 0; a < values; a++)
					out[from + a * unit + b] = mixed[b * values + a];
			memcpy(out + from + values * unit, mixed + values * unit, size - values * unit);
		}
	}
	free(mixed);
	return err;
}

/* ----------------------------------------------------------------- values */

typedef enum { T_NONE, T_HALF, T_FLOAT, T_DOUBLE, T_INT32, T_INT64, T_BYTE, T_INDEX } Scalar;

typedef struct
{
	Scalar scalar;
	int parts;             /* 3 for a vector */
	int stored_half;       /* the many values are; those on their own are not */
	int cells;             /* the voxels say nothing more than that they are there */
	int leaf_log, mid_log, top_log;
} Type;

static size_t scalar_size(Scalar s)
{
	return s == T_BYTE ? 1 : s == T_HALF ? 2 : s == T_DOUBLE || s == T_INT64 ? 8 : 4;
}

static int read_type(const VdbGrid *g, Type *t)
{
	static const struct { const char *name; u8 scalar, parts, cells; } types[] =
	{
		{"half", T_HALF, 1, 0}, {"float", T_FLOAT, 1, 0}, {"double", T_DOUBLE, 1, 0}, {"int32", T_INT32, 1, 0}, {"int64", T_INT64, 1, 0},
		{"vec3h", T_HALF, 3, 0}, {"vec3s", T_FLOAT, 3, 0}, {"vec3d", T_DOUBLE, 3, 0}, {"vec3i", T_INT32, 3, 0},
		{"bool", T_BYTE, 1, 1}, {"mask", T_BYTE, 1, 1}, {"ptdataidx32", T_INDEX, 1, 1}, {"ptidx32", T_INDEX, 1, 1}
	};
	const char *s = g->type;
	size_t i, n;
	memset(t, 0, sizeof(*t));
	if (strncmp(s, "Tree_", 5))
		return 0;
	s += 5;
	for (i = 0; i < sizeof(types) / sizeof(*types); i++)
	{
		n = strlen(types[i].name);
		if (!strncmp(s, types[i].name, n) && s[n] == '_')
			break;
	}
	if (i == sizeof(types) / sizeof(*types))
		return 0;
	t->scalar = (Scalar)types[i].scalar;
	t->parts = types[i].parts;
	t->cells = types[i].cells;
	t->stored_half = g->half && (t->scalar == T_FLOAT || t->scalar == T_DOUBLE);
	/* the sizes of the nodes, as powers of two; what follows describes the
	 * points of a grid of points */
	s += n + 1;
	if (s[0] < '1' || s[0] > '6' || s[1] != '_' || s[2] < '1' || s[2] > '6' || s[3] != '_' || s[4] < '1' || s[4] > '5' || (s[5] && s[5] != '_'))
		return 0;
	t->top_log = s[0] - '0';
	t->mid_log = s[2] - '0';
	t->leaf_log = s[4] - '0';
	return 1;
}

static float scalar(const u8 *p, Scalar s)
{
	float v;
	switch (s)
	{
	case T_HALF: v = from_half(p[0] | (u32)p[1] << 8); break;
	case T_FLOAT: v = rdf(p); break;
	case T_DOUBLE:
	{
		double d = rdd(p);
		v = d > -1e38 && d < 1e38 ? (float)d : NAN;
		break;
	}
	case T_INT32: v = (float)(int32_t)rd32(p); break;
	case T_INT64: v = (float)(int64_t)rd64(p); break;
	case T_BYTE: v = *p ? 1.f : 0.f; break;
	default: v = (float)rd32(p);
	}
	return v > -1e30f && v < 1e30f ? v : 0;
}

/* A value; of a vector, its length. */
static float value(const u8 *p, const Type *t, int half)
{
	Scalar s = half ? T_HALF : t->scalar;
	float x, y, z;
	if (t->parts == 1)
		return scalar(p, s);
	x = scalar(p, s);
	y = scalar(p + scalar_size(s), s);
	z = scalar(p + 2 * scalar_size(s), s);
	return (float)sqrt((double)x * x + (double)y * y + (double)z * z);
}

typedef struct
{
	const VdbFile *f;
	Type type;
	u32 packing;
	float background, negative;
	In in;
	u8 *raw;               /* room for the values of a node */
	size_t room;
} Reader;

static int on(const u8 *mask, u32 i) { return mask[i >> 3] >> (i & 7) & 1; }

static u32 count_on(const u8 *mask, u32 n)
{
	u32 i, c = 0;
	for (i = 0; i < n / 8; i++)
	{
		u32 b = mask[i];
		for (; b; b &= b - 1)
			c++;
	}
	return c;
}

/* The values of a node of n voxels or children, count of which are stored
 * unless the active ones only are. out may be NULL: they are passed. */
static void read_values(Reader *r, u32 n, u32 count, const u8 *active, float *out)
{
	const Type *t = &r->type;
	int half = t->stored_half;
	size_t whole = scalar_size(t->scalar) * t->parts, each = half ? (size_t)2 * t->parts : whole, bytes, i, k;
	int how = 6;
	float other[2];
	const u8 *select = NULL, *p;
	other[0] = other[1] = r->background;
	if (r->f->version >= 222)
	{
		p = take(&r->in, 1);
		how = p ? *p : 6;
		if (how > 6)
		{
			r->in.err = VDB_ERR_DAMAGED;
			return;
		}
	}
	if (how)
		other[0] = r->negative;
	if (how == 2 || how == 4 || how == 5)
	{
		if ((p = take(&r->in, whole)))
			other[0] = value(p, t, 0);
		if (how == 5 && (p = take(&r->in, whole)))
			other[1] = value(p, t, 0);
	}
	if (how == 3 || how == 4 || how == 5)
		select = take(&r->in, n / 8);
	if (!(r->packing & PACK_ACTIVE))
		how = 6;
	if (how != 6)
		count = count_on(active, n);
	bytes = count * each;
	if (r->packing & (PACK_ZIP | PACK_BLOSC) && !(half && !count))
	{
		int64_t size = (int64_t)get64(&r->in);
		if (size <= 0)
		{
			if (size != -(int64_t)bytes)
			{
				if (!r->in.err)
					r->in.err = VDB_ERR_DAMAGED;
				return;
			}
			p = take(&r->in, bytes);
		}
		else
		{
			const u8 *packed = (uint64_t)size > SIZE_MAX ? NULL : take(&r->in, (size_t)size);
			if (!packed)
			{
				r->in.err = VDB_ERR_DAMAGED;
				return;
			}
			p = r->raw;
			if (out)
			{
				int err = r->packing & PACK_BLOSC ? blosc(packed, (size_t)size, r->raw, bytes) :
				          inflate_to(packed, (size_t)size, r->raw, bytes) ? VDB_OK : VDB_ERR_DAMAGED;
				if (err)
				{
					r->in.err = err;
					return;
				}
			}
		}
	}
	else
		p = take(&r->in, bytes);
	if (r->in.err || !out)
		return;
	if (how == 6)
		for (i = 0; i < count; i++)
			out[i] = value(p + i * each, t, half);
	else
		for (i = 0, k = 0; i < n; i++)
			out[i] = on(active, (u32)i) ? value(p + each * k++, t, half) : other[select ? on(select, (u32)i) : 0];
}

/* ------------------------------------------------------------------- tree */

typedef struct { int at[3]; const u8 *mask; } Leaf;
typedef struct { int at[3], log; float v; u8 active; } Tile;

typedef struct
{
	Leaf *leaf;
	size_t nleaf, cleaf;
	Tile *tile;
	size_t ntile, ctile;
	int lo[3], hi[3];      /* of the active voxels, hi excluded */
} Tree;

static int grow(void **p, size_t n, size_t *room, size_t each)
{
	void *q;
	if (n < *room)
		return 1;
	q = realloc(*p, (*room ? *room * 2 : 256) * each);
	if (!q)
		return 0;
	*p = q;
	*room = *room ? *room * 2 : 256;
	return 1;
}

static void extend(Tree *t, const int *lo, const int *hi)
{
	int i;
	for (i = 0; i < 3; i++)
	{
		if (lo[i] < t->lo[i]) t->lo[i] = lo[i];
		if (hi[i] > t->hi[i]) t->hi[i] = hi[i];
	}
}

/* far enough for any scene, and for no sum to overflow */
#define REACH (1 << 28)

static int inside(const int *at)
{
	return at[0] >= -REACH && at[0] <= REACH && at[1] >= -REACH && at[1] <= REACH && at[2] >= -REACH && at[2] <= REACH;
}

static void add_tile(Reader *r, Tree *t, const int *at, int log, float v, int active)
{
	Tile *k;
	int i, hi[3];
	if ((v == r->background && !active) || !inside(at))
		return;
	if (!grow((void **)&t->tile, t->ntile, &t->ctile, sizeof(Tile)))
	{
		r->in.err = VDB_ERR_MEMORY;
		return;
	}
	k = &t->tile[t->ntile++];
	memcpy(k->at, at, sizeof(k->at));
	k->log = log;
	k->v = v;
	k->active = (u8)active;
	for (i = 0; i < 3; i++)
		hi[i] = at[i] + (1 << log);
	if (active)
		extend(t, at, hi);
}

static void add_leaf(Reader *r, Tree *t, const int *at)
{
	int log = r->type.leaf_log, lo[3], hi[3], i, x, y, z;
	u32 n = 1u << 3 * log, k;
	const u8 *mask;
	/* less than 8 bits have no byte of their own: such trees do not exist */
	if (log < 1)
	{
		r->in.err = VDB_ERR_TYPE;
		return;
	}
	mask = take(&r->in, n / 8);
	if (!mask)
		return;
	if (!inside(at))
	{
		r->in.err = VDB_ERR_DAMAGED;
		return;
	}
	if (!grow((void **)&t->leaf, t->nleaf, &t->cleaf, sizeof(Leaf)))
	{
		r->in.err = VDB_ERR_MEMORY;
		return;
	}
	memcpy(t->leaf[t->nleaf].at, at, sizeof(lo));
	t->leaf[t->nleaf++].mask = mask;
	for (i = 0; i < 3; i++)
	{
		lo[i] = INT_MAX;
		hi[i] = INT_MIN;
	}
	for (k = 0; k < n; k++)
	{
		if (!(k & 7) && !mask[k >> 3])
		{
			k += 7;
			continue;
		}
		if (!on(mask, k))
			continue;
		x = at[0] + (int)(k >> 2 * log);
		y = at[1] + (int)(k >> log & ((1u << log) - 1));
		z = at[2] + (int)(k & ((1u << log) - 1));
		if (x < lo[0]) lo[0] = x;
		if (x >= hi[0]) hi[0] = x + 1;
		if (y < lo[1]) lo[1] = y;
		if (y >= hi[1]) hi[1] = y + 1;
		if (z < lo[2]) lo[2] = z;
		if (z >= hi[2]) hi[2] = z + 1;
	}
	if (lo[0] < hi[0])
		extend(t, lo, hi);
}

/* A node of either level: top is 1 for the first below the root. */
static void read_node(Reader *r, Tree *t, const int *at, int top)
{
	int log = top ? r->type.top_log : r->type.mid_log, below = r->type.leaf_log + (top ? r->type.mid_log : 0);
	u32 n = 1u << 3 * log, i, k = 0;
	const u8 *child = take(&r->in, n / 8), *active = take(&r->in, n / 8);
	int old = r->f->version < 222;
	float *v;
	if (!active)
		return;
	v = malloc(n * sizeof(float));
	if (!v)
	{
		r->in.err = VDB_ERR_MEMORY;
		return;
	}
	/* once the children were left out of the values */
	read_values(r, n, old ? n - count_on(child, n) : n, active, v);
	for (i = 0; i < n && !r->in.err; i++)
	{
		int to[3];
		to[0] = at[0] + (int)((i >> 2 * log) << below);
		to[1] = at[1] + (int)((i >> log & ((1u << log) - 1)) << below);
		to[2] = at[2] + (int)((i & ((1u << log) - 1)) << below);
		if (!on(child, i))
			add_tile(r, t, to, below, v[old ? k++ : i], on(active, i));
		else if (top)
			read_node(r, t, to, 0);
		else
			add_leaf(r, t, to);
	}
	free(v);
}

static void read_tree(Reader *r, Tree *t)
{
	size_t whole = scalar_size(r->type.scalar) * r->type.parts;
	int log = r->type.leaf_log + r->type.mid_log + r->type.top_log, at[3], i;
	u32 tiles, children, n;
	const u8 *p;
	for (i = 0; i < 3; i++)
	{
		t->lo[i] = INT_MAX;
		t->hi[i] = INT_MIN;
	}
	get32(&r->in);         /* the number of buffers, 1 */
	p = take(&r->in, whole);
	if (!p)
		return;
	r->background = value(p, &r->type, 0);
	r->negative = r->type.parts == 1 ? -r->background : r->background;
	tiles = get32(&r->in);
	children = get32(&r->in);
	for (n = 0; n < tiles && !r->in.err; n++)
	{
		p = take(&r->in, 12 + whole + 1);
		if (!p)
			return;
		for (i = 0; i < 3; i++)
			at[i] = (int)rd32(p + 4 * i);
		add_tile(r, t, at, log, value(p + 12, &r->type, 0), p[12 + whole] != 0);
	}
	for (n = 0; n < children && !r->in.err; n++)
	{
		p = take(&r->in, 12);
		if (!p)
			return;
		for (i = 0; i < 3; i++)
			at[i] = (int)rd32(p + 4 * i);
		if (!inside(at))
		{
			r->in.err = VDB_ERR_DAMAGED;
			return;
		}
		read_node(r, t, at, 1);
	}
}

/* ------------------------------------------------------------------ boxes */

/* How much of a tile falls in cell c, along an axis. */
static int part(int from, int to, int cell, int step)
{
	int a = cell * step, b = a + step;
	if (from > a) a = from;
	if (to < b) b = to;
	return b > a ? b - a : 0;
}

static void put_tile(const Tile *k, const Tree *t, VdbVolume *o, float v)
{
	int lo[3], hi[3], a[3], b[3], i, x, y, z;
	for (i = 0; i < 3; i++)
	{
		/* in voxels from the corner of the box */
		long long from = (long long)k->at[i] - t->lo[i], to = from + (1LL << k->log), end = (long long)o->n[i] * o->step;
		if (to <= 0 || from >= end)
			return;
		lo[i] = (int)(from < 0 ? 0 : from);
		hi[i] = (int)(to > end ? end : to);
		a[i] = lo[i] / o->step;
		b[i] = (hi[i] - 1) / o->step;
	}
	for (x = a[0]; x <= b[0]; x++)
		for (y = a[1]; y <= b[1]; y++)
		{
			float *row = o->v + ((size_t)x * o->n[1] + y) * o->n[2];
			float w = v * (float)part(lo[0], hi[0], x, o->step) * (float)part(lo[1], hi[1], y, o->step);
			for (z = a[2]; z <= b[2]; z++)
				row[z] += w * (float)part(lo[2], hi[2], z, o->step);
		}
}

static int load_values(Reader *r, const Tree *t, VdbVolume *o)
{
	int log = r->type.leaf_log, side = 1 << log, step = o->step, x, y, z;
	u32 n = 1u << 3 * log, i;
	float *v = malloc(n * sizeof(float)), scale;
	size_t k, cells = (size_t)o->n[0] * o->n[1] * o->n[2];
	int cellular = o->kind == VDB_CELLS;
	if (!v)
		return VDB_ERR_MEMORY;
	for (k = 0; k < t->ntile; k++)
	{
		float d = cellular ? (t->tile[k].active ? 1.f : 0.f) : t->tile[k].v - r->background;
		if (d != 0)
			put_tile(&t->tile[k], t, o, d);
	}
	for (k = 0; k < t->nleaf && !r->in.err; k++)
	{
		const Leaf *l = &t->leaf[k];
		const u8 *mask = l->mask;
		if (!cellular)
		{
			int buffers = 1;
			const u8 *p;
			mask = take(&r->in, n / 8);
			if (r->f->version < 222 && (p = take(&r->in, 13)))
				buffers = p[12];
			if (!mask)
				break;
			read_values(r, n, n, mask, v);
			/* what old programs kept for their own use */
			for (; buffers > 1 && !r->in.err; buffers--)
				read_values(r, n, n, mask, NULL);
			if (r->in.err)
				break;
		}
		for (i = 0; i < n; i++)
		{
			float d = cellular ? (float)on(mask, i) : v[i] - r->background;
			if (d == 0)
				continue;
			x = l->at[0] - t->lo[0] + (int)(i >> 2 * log);
			y = l->at[1] - t->lo[1] + (int)(i >> log & (u32)(side - 1));
			z = l->at[2] - t->lo[2] + (int)(i & (u32)(side - 1));
			if (x < 0 || y < 0 || z < 0)
				continue;
			x /= step;
			y /= step;
			z /= step;
			if (x < o->n[0] && y < o->n[1] && z < o->n[2])
				o->v[((size_t)x * o->n[1] + y) * o->n[2] + z] += d;
		}
	}
	free(v);
	if (r->in.err)
		return r->in.err;
	scale = 1.f / ((float)step * step * step);
	o->background = cellular ? 0 : r->background;
	/* a cell is there when a few of its voxels are: points are far apart */
	if (cellular && step > 1)
		scale = 1.f / (float)(step * step);
	for (k = 0; k < cells; k++)
	{
		o->v[k] = o->background + o->v[k] * scale;
		if (cellular && o->v[k] > 1)
			o->v[k] = 1;
	}
	return VDB_OK;
}

/* -------------------------------------------------------------- transform */

/* Rows are the axes of a voxel, then where voxel 0, 0, 0 is. */
static int read_map(In *in, double m[4][3])
{
	char type[64];
	int i, k, scale, move;
	const u8 *p;
	memset(m, 0, 12 * sizeof(double));
	for (i = 0; i < 3; i++)
		m[i][i] = 1;
	get_string(in, type, sizeof(type));
	if (in->err)
		return in->err;
	if (!strcmp(type, "AffineMap") || !strcmp(type, "UnitaryMap"))
	{
		p = take(in, 128);
		for (i = 0; p && i < 4; i++)
			for (k = 0; k < 3; k++)
				m[i][k] = rdd(p + 32 * i + 8 * k);
	}
	else if (!strcmp(type, "NonlinearFrustumMap"))
	{
		/* a box, the taper and the depth, then the map of the front, whose
		 * form goes by its name. What narrows towards the eye is shown
		 * straight. */
		take(in, 48 + 16);
		get_string(in, type, sizeof(type));
		take(in, 128);
	}
	else
	{
		move = strstr(type, "TranslateMap") || !strcmp(type, "TranslationMap");
		scale = strstr(type, "Scale") != NULL;
		if (!move && !scale)
			return VDB_ERR_TYPE;
		if (move && (p = take(in, 24)))
			for (k = 0; k < 3; k++)
				m[3][k] = rdd(p + 8 * k);
		/* the scale, then the size of a voxel and three things that follow
		 * from it */
		if (scale && (p = take(in, 5 * 24)))
			for (k = 0; k < 3; k++)
				m[k][k] = rdd(p + 8 * k);
	}
	for (i = 0; i < 4 && !in->err; i++)
		for (k = 0; k < 3; k++)
			if (!(m[i][k] > -1e12 && m[i][k] < 1e12))
				return VDB_ERR_DAMAGED;
	return in->err;
}

/* What a file or a grid says of itself; g may be NULL. */
static void read_meta(In *in, VdbGrid *g, int *z_up)
{
	u32 n = get32(in), i, size, k;
	for (i = 0; i < n && !in->err; i++)
	{
		char name[64], type[32];
		const u8 *p;
		get_string(in, name, sizeof(name));
		get_string(in, type, sizeof(type));
		size = get32(in);
		p = take(in, size);
		if (!p || strcmp(type, "string"))
			continue;
		if (g && !strcmp(name, "class"))
		{
			k = size < sizeof(g->what) ? size : (u32)sizeof(g->what) - 1;
			memcpy(g->what, p, k);
			g->what[k] = 0;
		}
		else if (!strcmp(name, "creator"))
			for (k = 0; k + 7 <= size; k++)
				if (!memcmp(p + k + 1, "lender", 6) && (p[k] == 'B' || p[k] == 'b'))
					*z_up = 1;
	}
}

/* ------------------------------------------------------------------- file */

int vdb_can_load(const VdbGrid *g)
{
	Type t;
	return read_type(g, &t);
}

static int start(const VdbFile *f, const VdbGrid *g, Reader *r)
{
	memset(r, 0, sizeof(*r));
	if (!read_type(g, &r->type))
		return VDB_ERR_TYPE;
	if (g->at > f->size)
		return VDB_ERR_DAMAGED;
	r->f = f;
	r->in.p = f->data + g->at;
	r->in.end = f->data + f->size;
	r->packing = f->version >= 222 ? get32(&r->in) : f->compression;
	r->room = (size_t)32768 * 8;
	if (r->type.top_log == 6 || r->type.mid_log == 6)
		r->room *= 8;
	r->room *= r->type.parts;
	r->raw = malloc(r->room);
	return r->raw ? r->in.err : VDB_ERR_MEMORY;
}

int vdb_load(const VdbFile *f, const VdbGrid *g, VdbKind kind, size_t max_cells, VdbVolume *o)
{
	Reader r;
	Tree t;
	double m[4][3];
	int err, i, k, up;
	VdbGrid spare;
	memset(o, 0, sizeof(*o));
	memset(&t, 0, sizeof(t));
	err = start(f, g, &r);
	if (err)
	{
		free(r.raw);
		return err;
	}
	o->kind = r.type.cells ? VDB_CELLS : kind;
	read_meta(&r.in, &spare, &up);
	err = read_map(&r.in, m);
	if (!err)
	{
		read_tree(&r, &t);
		err = r.in.err;
	}
	if (!err && t.lo[0] >= t.hi[0])
		err = VDB_ERR_EMPTY;
	if (!err)
	{
		double cells;
		/* room around, for what is drawn to end before the box does */
		for (i = 0; i < 3; i++)
		{
			t.lo[i] -= 2;
			t.hi[i] += 2;
		}
		for (o->step = 1;; o->step++)
		{
			for (i = 0, cells = 1; i < 3; i++)
			{
				o->n[i] = (int)(((long long)t.hi[i] - t.lo[i] + o->step - 1) / o->step);
				cells *= o->n[i];
			}
			if (cells <= (double)max_cells)
				break;
			/* at once near the size that will do */
			i = (int)(o->step * cube_root(cells / (double)max_cells)) - 1;
			if (i > o->step)
				o->step = i;
		}
		o->v = calloc((size_t)cells, sizeof(float));
		if (!o->v)
			err = VDB_ERR_MEMORY;
	}
	if (!err)
		err = load_values(&r, &t, o);
	if (!err)
	{
		double volume;
		for (k = 0; k < 3; k++)
		{
			for (i = 0; i < 3; i++)
				o->to_world[i][k] = m[i][k] * o->step;
			/* voxels have their middle on whole numbers */
			o->to_world[3][k] = m[3][k] + (t.lo[0] - 0.5) * m[0][k] + (t.lo[1] - 0.5) * m[1][k] + (t.lo[2] - 0.5) * m[2][k];
		}
		volume = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
		         m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
		o->voxel = cube_root(fabs(volume));
		if (!(o->voxel > 1e-9 && o->voxel < 1e9))
			err = VDB_ERR_DAMAGED;
	}
	free(t.leaf);
	free(t.tile);
	free(r.raw);
	if (err)
		vdb_free(o);
	return err;
}

void vdb_free(VdbVolume *v)
{
	free(v->v);
	v->v = NULL;
}

/* Passes a grid of a file without places, to find the next. */
static int pass(VdbFile *f, VdbGrid *g)
{
	Reader r;
	Tree t;
	double m[4][3];
	size_t k;
	int up, err = start(f, g, &r);
	memset(&t, 0, sizeof(t));
	if (!err)
	{
		read_meta(&r.in, g, &up);
		err = read_map(&r.in, m);
	}
	if (!err && !r.type.cells)
	{
		read_tree(&r, &t);
		for (k = 0; k < t.nleaf && !r.in.err; k++)
		{
			u32 n = 1u << 3 * r.type.leaf_log;
			const u8 *mask = take(&r.in, n / 8);
			if (f->version < 222)
				take(&r.in, 13);
			if (mask)
				read_values(&r, n, n, mask, NULL);
		}
		err = r.in.err;
		g->end = (size_t)(r.in.p - f->data);
	}
	else if (!err)
		err = VDB_ERR_TYPE;
	free(t.leaf);
	free(t.tile);
	free(r.raw);
	return err;
}

int vdb_open(VdbFile *f, const u8 *data, size_t size)
{
	In in;
	u32 n, i;
	const u8 *p;
	memset(f, 0, sizeof(*f));
	f->data = data;
	f->size = size;
	in.p = data;
	in.end = data + size;
	in.err = 0;
	p = take(&in, 21);
	if (!p || memcmp(p, " BDV\0\0\0", 8))
		return VDB_ERR_FORMAT;
	f->version = rd32(p + 8);
	if (f->version < 220)
		return VDB_ERR_VERSION;
	f->seekable = p[20] != 0;
	f->compression = PACK_ZIP;
	if (f->version < 222 && (p = take(&in, 1)))
		f->compression = *p ? PACK_ZIP : 0;
	take(&in, 36);
	read_meta(&in, NULL, &f->z_up);
	n = get32(&in);
	if (in.err)
		return VDB_ERR_DAMAGED;
	/* each takes 36 bytes at least */
	if (n > size / 36)
		n = (u32)(size / 36);
	f->grid = calloc(n ? n : 1, sizeof(VdbGrid));
	if (!f->grid)
		return VDB_ERR_MEMORY;
	for (i = 0; i < n && !in.err; i++)
	{
		VdbGrid *g = &f->grid[f->ngrid];
		char parent[64], *s;
		uint64_t at, end;
		get_string(&in, g->name, sizeof(g->name));
		/* grids of one name are told apart by what follows a mark */
		if ((s = strchr(g->name, 0x1e)))
			*s = 0;
		get_string(&in, g->type, sizeof(g->type));
		if ((s = strstr(g->type, "_HalfFloat")))
		{
			*s = 0;
			g->half = 1;
		}
		get_string(&in, parent, sizeof(parent));
		if (f->seekable)
		{
			at = get64(&in);
			get64(&in);
			end = get64(&in);
			if (in.err || at > size || end > size || end < at)
				break;
			g->at = (size_t)at;
			g->end = (size_t)end;
			in.p = data + end;
			if (!*parent)
			{
				In m;
				m.p = data + at;
				m.end = data + size;
				m.err = 0;
				if (f->version >= 222)
					take(&m, 4);
				g->z_up = f->z_up;
				read_meta(&m, g, &g->z_up);
				f->ngrid++;
			}
			else
				/* a second use of a grid, in another place */
				memset(g, 0, sizeof(*g));
		}
		else
		{
			/* the places are left at zero */
			take(&in, 24);
			g->at = (size_t)(in.p - data);
			f->ngrid++;
			if (pass(f, g) || !g->end)
				break;
			in.p = data + g->end;
		}
	}
	return f->ngrid ? VDB_OK : in.err ? VDB_ERR_DAMAGED : VDB_ERR_EMPTY;
}

void vdb_close(VdbFile *f)
{
	free(f->grid);
	f->grid = NULL;
}

static int is_named(const char *name, const char *const *list)
{
	for (; *list; list++)
	{
		size_t i, n = strlen(*list);
		for (i = 0; i < n && (name[i] | 32) == (*list)[i]; i++)
			;
		if (i == n)
			return 1;
	}
	return 0;
}

int vdb_choose(const VdbFile *f, const VdbGrid **shape, VdbKind *kind, const VdbGrid **fire)
{
	static const char *const densities[] = {"density", "smoke", "soot", "cloud", "fog", NULL};
	static const char *const fires[] = {"temperature", "flame", "fire", "heat", "burn", "fuel", NULL};
	int i, best = 0;
	*shape = *fire = NULL;
	for (i = 0; i < f->ngrid; i++)
	{
		const VdbGrid *g = &f->grid[i];
		Type t;
		int score, surface = !strcmp(g->what, "level set");
		if (!read_type(g, &t))
			continue;
		if (t.parts == 1 && !t.cells && !surface && is_named(g->name, fires))
		{
			if (!*fire)
				*fire = g;
			continue;
		}
		score = t.parts > 1 ? 1 : t.cells ? 2 : t.scalar >= T_INT32 ? 3 : is_named(g->name, densities) ? 6 : surface ? 5 : 4;
		if (score > best)
		{
			best = score;
			*shape = g;
			*kind = t.cells ? VDB_CELLS : surface ? VDB_SURFACE : VDB_FOG;
		}
	}
	/* speed alone says little of a fire */
	if (*fire && best < 4)
		*shape = NULL;
	if (*fire && *shape && *kind == VDB_SURFACE)
		*fire = NULL;
	if (!*shape && !*fire)
		return VDB_ERR_TYPE;
	return VDB_OK;
}
