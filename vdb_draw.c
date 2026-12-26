/*
 *  The picture of a volume: see vdb.h. Rays go through the box of cells, a
 *  block of them at a time where there is nothing. Smoke scatters the light of a
 *  sun and of the sky, fire gives its own, surfaces are drawn as in clay.
 */
#include "vdb.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define BLOCK 8
#define MAX_CELLS (28u << 20)
#define FIRE_CELLS (8u << 20)

typedef struct { float x, y, z; } V3;

static V3 v3(double x, double y, double z) { V3 v; v.x = (float)x; v.y = (float)y; v.z = (float)z; return v; }
static V3 add(V3 a, V3 b, float k) { return v3(a.x + b.x * k, a.y + b.y * k, a.z + b.z * k); }
static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 unit(V3 a) { float n = sqrtf(dot(a, a)); return n > 0 ? v3(a.x / n, a.y / n, a.z / n) : a; }
static V3 cross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }

/* A volume made ready: from the world to its cells, and which blocks matter. */
typedef struct
{
	VdbVolume v;
	double to_cell[4][3];
	int b[3];
	unsigned char *full;
	float low, high;           /* of the values, for fire */
} Field;

struct VdbPicture
{
	Field shape, fire;
	int has_shape, has_fire;
	int m[3];                  /* the light that gets to each cell of a coarser box */
	int coarse;
	float *light;
	float thickness;           /* of smoke, per unit of density and of length */
	unsigned int width, height;
	V3 eye, right, up, ahead, sun, above;
	float tan_x, tan_y;
};

static int invert(const double a[4][3], double o[4][3])
{
	double c[3][3], det;
	int i, k;
	for (i = 0; i < 3; i++)
		for (k = 0; k < 3; k++)
			c[k][i] = a[(i + 1) % 3][(k + 1) % 3] * a[(i + 2) % 3][(k + 2) % 3] - a[(i + 1) % 3][(k + 2) % 3] * a[(i + 2) % 3][(k + 1) % 3];
	det = a[0][0] * c[0][0] + a[0][1] * c[1][0] + a[0][2] * c[2][0];
	if (!(fabs(det) > 1e-300))
		return 0;
	for (i = 0; i < 3; i++)
		for (k = 0; k < 3; k++)
			o[i][k] = c[i][k] / det;
	for (k = 0; k < 3; k++)
		o[3][k] = -(a[3][0] * o[0][k] + a[3][1] * o[1][k] + a[3][2] * o[2][k]);
	return 1;
}

static V3 through(const double m[4][3], V3 p, int point)
{
	return v3(p.x * m[0][0] + p.y * m[1][0] + p.z * m[2][0] + point * m[3][0], p.x * m[0][1] + p.y * m[1][1] + p.z * m[2][1] + point * m[3][1],
	          p.x * m[0][2] + p.y * m[1][2] + p.z * m[2][2] + point * m[3][2]);
}

/* The value at a place, in cells: from the eight around it. */
static float sample(const VdbVolume *v, V3 p)
{
	float x = p.x - 0.5f, y = p.y - 0.5f, z = p.z - 0.5f, fx, fy, fz, a, b, c, d;
	int i, k, l, ny = v->n[1], nz = v->n[2];
	const float *q;
	if (!(x >= 0 && y >= 0 && z >= 0 && x < v->n[0] - 1 && y < ny - 1 && z < nz - 1))
		return v->background;
	i = (int)x;
	k = (int)y;
	l = (int)z;
	fx = x - i;
	fy = y - k;
	fz = z - l;
	q = v->v + ((size_t)i * ny + k) * nz + l;
	a = q[0] + (q[1] - q[0]) * fz;
	b = q[nz] + (q[nz + 1] - q[nz]) * fz;
	q += (size_t)ny * nz;
	c = q[0] + (q[1] - q[0]) * fz;
	d = q[nz] + (q[nz + 1] - q[nz]) * fz;
	a += (b - a) * fy;
	c += (d - c) * fy;
	return a + (c - a) * fx;
}

/* What of the values is worth a stop: below 0 of a surface, above of others. */
static float level(const VdbVolume *v)
{
	return v->kind == VDB_CELLS ? 0.2f : 0;
}

static int prepare(Field *f, float over)
{
	const VdbVolume *v = &f->v;
	int i, x, y, z;
	size_t n;
	if (!invert((const double (*)[3])v->to_world, f->to_cell))
		return VDB_ERR_DAMAGED;
	for (i = 0; i < 3; i++)
		f->b[i] = (v->n[i] + BLOCK - 1) / BLOCK;
	n = (size_t)f->b[0] * f->b[1] * f->b[2];
	f->full = calloc(n, 1);
	if (!f->full)
		return VDB_ERR_MEMORY;
	for (x = 0; x < v->n[0]; x++)
		for (y = 0; y < v->n[1]; y++)
		{
			const float *row = v->v + ((size_t)x * v->n[1] + y) * v->n[2];
			for (z = 0; z < v->n[2]; z++)
				if (v->kind == VDB_SURFACE ? row[z] < 0 : row[z] > over)
				{
					/* it is felt one cell around */
					int a[3], b[3], c[3];
					a[0] = x; a[1] = y; a[2] = z;
					for (i = 0; i < 3; i++)
					{
						b[i] = (a[i] + 1 < v->n[i] ? a[i] + 1 : a[i]) / BLOCK;
						a[i] = (a[i] ? a[i] - 1 : 0) / BLOCK;
					}
					if (a[0] == b[0] && a[1] == b[1] && a[2] == b[2])
					{
						f->full[((size_t)a[0] * f->b[1] + a[1]) * f->b[2] + a[2]] = 1;
						continue;
					}
					for (c[0] = a[0]; c[0] <= b[0]; c[0]++)
						for (c[1] = a[1]; c[1] <= b[1]; c[1]++)
							for (c[2] = a[2]; c[2] <= b[2]; c[2]++)
								f->full[((size_t)c[0] * f->b[1] + c[1]) * f->b[2] + c[2]] = 1;
				}
		}
	return VDB_OK;
}

/* Where a ray enters and leaves a box of n cells. */
static int clip(const int *n, V3 o, V3 d, float *from, float *to)
{
	float a[3], b[3];
	int i;
	a[0] = o.x; a[1] = o.y; a[2] = o.z;
	b[0] = d.x; b[1] = d.y; b[2] = d.z;
	for (i = 0; i < 3; i++)
	{
		float s, t;
		if (fabsf(b[i]) < 1e-12f)
		{
			if (a[i] < 0 || a[i] > n[i])
				return 0;
			continue;
		}
		s = -a[i] / b[i];
		t = (n[i] - a[i]) / b[i];
		if (s > t) { float u = s; s = t; t = u; }
		if (s > *from) *from = s;
		if (t < *to) *to = t;
	}
	return *from < *to;
}

/* The length of the ray that can be passed from here, 0 if it is to be read. */
static float empty(const Field *f, V3 p, V3 d)
{
	float a[3], b[3], best = 1e30f;
	int i, at[3];
	a[0] = p.x; a[1] = p.y; a[2] = p.z;
	b[0] = d.x; b[1] = d.y; b[2] = d.z;
	for (i = 0; i < 3; i++)
	{
		at[i] = (int)(a[i] / BLOCK);
		if (a[i] < 0) at[i] = 0;
		if (at[i] >= f->b[i]) at[i] = f->b[i] - 1;
	}
	if (f->full[((size_t)at[0] * f->b[1] + at[1]) * f->b[2] + at[2]])
		return 0;
	for (i = 0; i < 3; i++)
	{
		float t;
		if (fabsf(b[i]) < 1e-12f)
			continue;
		t = ((at[i] + (b[i] > 0)) * (float)BLOCK - a[i]) / b[i];
		if (t < best) best = t;
	}
	return best > 0 ? best : 1e-6f;
}

/* ------------------------------------------------------------------ smoke */

/* How much smoke a ray meets, in density times length of the world. */
static float smoke_on(const Field *f, V3 o, V3 d, float step, float enough)
{
	V3 q = through((const double (*)[3])f->to_cell, o, 1), e = through((const double (*)[3])f->to_cell, d, 0);
	float t = 0, end = 1e30f, sum = 0;
	if (!clip(f->v.n, q, e, &t, &end))
		return 0;
	t += step * 0.5f;
	while (t < end && sum < enough)
	{
		V3 p = add(q, e, t);
		float jump = empty(f, p, e);
		if (jump > 0)
		{
			t += jump > step ? jump : step;
			continue;
		}
		p.x = sample(&f->v, p);
		if (p.x > 0)
			sum += p.x * step;
		t += step;
	}
	return sum;
}

static int by_value(const void *a, const void *b)
{
	float x = *(const float *)a, y = *(const float *)b;
	return x < y ? -1 : x > y;
}

static V3 ray(const VdbPicture *p, float x, float y)
{
	return unit(add(add(p->ahead, p->right, x * p->tan_x), p->up, y * p->tan_y));
}

/* Densities have no unit that all programs share: the picture is exposed for
 * its thick parts to stop the light, and the thin ones to let it through. */
static int expose(VdbPicture *p)
{
	enum { ACROSS = 48 };
	float *s = malloc(ACROSS * ACROSS * sizeof(float)), step = (float)p->shape.v.voxel * p->shape.v.step * 2;
	int i, n = 0, k;
	if (!s)
		return VDB_ERR_MEMORY;
	for (i = 0; i < ACROSS * ACROSS; i++)
	{
		float v = smoke_on(&p->shape, p->eye, ray(p, (i % ACROSS + 0.5f) / ACROSS * 2 - 1, 1 - (i / ACROSS + 0.5f) / ACROSS * 2), step, 1e30f);
		if (v > 0)
			s[n++] = v;
	}
	p->thickness = 1;
	if (n)
	{
		qsort(s, n, sizeof(float), by_value);
		k = n * 9 / 10;
		/* what glows is to be seen through it */
		p->thickness = (p->has_fire ? 4.f : 9.f) / (s[k] > 1e-20f ? s[k] : 1e-20f);
	}
	free(s);
	return VDB_OK;
}

static int light_smoke(VdbPicture *p)
{
	const VdbVolume *v = &p->shape.v;
	float step = (float)v->voxel * v->step * 2;
	int i, x, y, z;
	size_t n, k = 0;
	p->coarse = 2;
	do
	{
		for (i = 0, n = 1; i < 3; i++)
		{
			p->m[i] = (v->n[i] + p->coarse - 1) / p->coarse + 1;
			n *= p->m[i];
		}
	} while (n > 1500000 && ++p->coarse);
	p->light = malloc(n * sizeof(float));
	if (!p->light)
		return VDB_ERR_MEMORY;
	if (p->coarse > 2)
		step = step * p->coarse / 2;
	for (x = 0; x < p->m[0]; x++)
		for (y = 0; y < p->m[1]; y++)
			for (z = 0; z < p->m[2]; z++, k++)
			{
				V3 c = v3(x * p->coarse, y * p->coarse, z * p->coarse);
				float s;
				if (c.x < v->n[0] && c.y < v->n[1] && c.z < v->n[2] && empty(&p->shape, c, v3(1, 1, 1)) > BLOCK)
				{
					p->light[k] = 1;
					continue;
				}
				s = smoke_on(&p->shape, through((const double (*)[3])v->to_world, c, 1), p->sun, step, 30 / p->thickness) * p->thickness;
				/* light that is scattered again and again goes further than a
				 * single ray would */
				p->light[k] = 0.65f * (float)exp(-s) + 0.35f * (float)exp(-0.25f * s);
			}
	return VDB_OK;
}

static float light_at(const VdbPicture *p, V3 c)
{
	float x = c.x / p->coarse, y = c.y / p->coarse, z = c.z / p->coarse, fx, fy, fz, s = 0;
	int i = (int)x, k = (int)y, l = (int)z, a;
	if (i < 0) i = 0;
	if (k < 0) k = 0;
	if (l < 0) l = 0;
	if (i > p->m[0] - 2) i = p->m[0] - 2;
	if (k > p->m[1] - 2) k = p->m[1] - 2;
	if (l > p->m[2] - 2) l = p->m[2] - 2;
	fx = x - i;
	fy = y - k;
	fz = z - l;
	for (a = 0; a < 8; a++)
		s += p->light[((size_t)(i + (a >> 2)) * p->m[1] + k + (a >> 1 & 1)) * p->m[2] + l + (a & 1)] *
		     (a & 4 ? fx : 1 - fx) * (a & 2 ? fy : 1 - fy) * (a & 1 ? fz : 1 - fz);
	return s;
}

/* The colour of fire, from what is barely hot to the hottest. */
static V3 glow(float h)
{
	V3 c;
	if (h > 1) h = 1;
	c.x = h * h * 9;
	c.y = h * h * h * 5;
	c.z = h * h * h * h * h * 2.2f;
	return c;
}

static void smoke_ray(const VdbPicture *p, V3 d, float jitter, float *c)
{
	const Field *a = p->has_shape ? &p->shape : NULL, *b = p->has_fire ? &p->fire : NULL, *any = a ? a : b;
	V3 qa = v3(0, 0, 0), ea = qa, qb = qa, eb = qa;
	float step = (float)any->v.voxel * any->v.step, t = 1e30f, end = 0, clear = 1, sum[3] = {0, 0, 0}, sky, heat;
	/* the smoke of a fire is dark */
	float white = b ? 0.22f : 1;
	int i;
	if (a)
	{
		float s = 0, e = 1e30f;
		qa = through((const double (*)[3])a->to_cell, p->eye, 1);
		ea = through((const double (*)[3])a->to_cell, d, 0);
		if (clip(a->v.n, qa, ea, &s, &e)) { t = s; end = e; }
	}
	if (b)
	{
		float s = 0, e = 1e30f;
		qb = through((const double (*)[3])b->to_cell, p->eye, 1);
		eb = through((const double (*)[3])b->to_cell, d, 0);
		if (clip(b->v.n, qb, eb, &s, &e)) { if (s < t) t = s; if (e > end) end = e; }
	}
	t += step * jitter;
	/* an ambient light that comes from above */
	sky = 0.5f;
	while (t < end && clear > 0.004f)
	{
		V3 q = v3(0, 0, 0), r = q;
		float ja = 1e30f, jb = 1e30f, jump, s;
		if (a) { q = add(qa, ea, t); ja = empty(a, q, ea); }
		if (b) { r = add(qb, eb, t); jb = empty(b, r, eb); }
		jump = ja < jb ? ja : jb;
		if (jump > 0)
		{
			t += jump > step ? jump : step;
			continue;
		}
		if (b && !(jb > 0) && (heat = sample(&b->v, r)) > b->low)
		{
			V3 g = glow((heat - b->low) / (b->high - b->low));
			/* over the size of the fire, the whole is seen as one light */
			float k = clear * step / (float)(b->v.voxel * b->v.step * (a ? 10 : 16));
			sum[0] += g.x * k;
			sum[1] += g.y * k;
			sum[2] += g.z * k;
			if (!a)
				clear *= (float)exp(-k / (clear > 0 ? clear : 1) * 0.5f);
		}
		if (a && !(ja > 0) && (s = sample(&a->v, q)) > 0)
		{
			float o = 1 - (float)exp(-s * step * p->thickness), l = light_at(p, q);
			static const float key[3] = {1.02f, 0.98f, 0.92f}, fill[3] = {0.23f, 0.26f, 0.31f};
			for (i = 0; i < 3; i++)
				sum[i] += clear * o * white * (key[i] * l * 0.85f + fill[i] * (0.6f + 0.8f * sky * l));
			clear *= 1 - o;
		}
		t += step;
	}
	for (i = 0; i < 3; i++)
		c[i] = c[i] * clear + sum[i];
}

/* --------------------------------------------------------------- surfaces */

/* Below zero inside, for both kinds. */
static float depth(const VdbVolume *v, V3 p)
{
	float s = sample(v, p);
	return v->kind == VDB_SURFACE ? s : level(v) - s;
}

/* The first crossing from t on; -1 for none. */
static float hit(const Field *f, V3 q, V3 e, float t, float end, float step)
{
	float from = t;
	int known = 0;
	while (t < end)
	{
		V3 p = add(q, e, t);
		float jump = empty(f, p, e), s;
		if (jump > 0)
		{
			t += jump + step * 0.01f;
			known = 0;
			continue;
		}
		s = depth(&f->v, p);
		if (s < 0)
		{
			int i;
			if (!known)
				return t;
			for (i = 0; i < 6; i++)
			{
				float m = (from + t) / 2;
				if (depth(&f->v, add(q, e, m)) < 0)
					t = m;
				else
					from = m;
			}
			return t;
		}
		from = t;
		known = 1;
		t += step;
	}
	return -1;
}

static void surface_ray(const VdbPicture *p, V3 d, float *c)
{
	const Field *f = &p->shape;
	const VdbVolume *v = &f->v;
	V3 q = through((const double (*)[3])f->to_cell, p->eye, 1), e = through((const double (*)[3])f->to_cell, d, 0), n, g, at, s;
	float t = 0, end = 1e30f, step = (float)v->voxel * v->step * 0.7f, k, light, sky, shine;
	static const float clay[3] = {0.72f, 0.70f, 0.67f};
	int i;
	if (!clip(v->n, q, e, &t, &end) || (t = hit(f, q, e, t, end, step)) < 0)
		return;
	at = add(q, e, t);
	g.x = depth(v, v3(at.x + 1, at.y, at.z)) - depth(v, v3(at.x - 1, at.y, at.z));
	g.y = depth(v, v3(at.x, at.y + 1, at.z)) - depth(v, v3(at.x, at.y - 1, at.z));
	g.z = depth(v, v3(at.x, at.y, at.z + 1)) - depth(v, v3(at.x, at.y, at.z - 1));
	/* what is upright to a surface goes the other way through a map */
	n = unit(v3(f->to_cell[0][0] * g.x + f->to_cell[0][1] * g.y + f->to_cell[0][2] * g.z,
	            f->to_cell[1][0] * g.x + f->to_cell[1][1] * g.y + f->to_cell[1][2] * g.z,
	            f->to_cell[2][0] * g.x + f->to_cell[2][1] * g.y + f->to_cell[2][2] * g.z));
	/* a surface may be open, and seen from behind */
	if (dot(n, d) > 0)
		n = v3(-n.x, -n.y, -n.z);
	light = dot(n, p->sun);
	if (light > 0)
	{
		V3 to = through((const double (*)[3])f->to_cell, p->sun, 0), o;
		s = unit(g);
		o = v3(at.x + s.x * 1.5f, at.y + s.y * 1.5f, at.z + s.z * 1.5f);
		t = 0;
		end = 1e30f;
		if (clip(v->n, o, to, &t, &end) && hit(f, o, to, t, end, step * 1.5f) >= 0)
			light = 0;
	}
	else
		light = 0;
	sky = 0.5f + 0.5f * dot(n, p->above);
	k = dot(n, unit(add(p->sun, d, -1)));
	shine = light > 0 && k > 0 ? (float)pow(k, 40) * 0.18f : 0;
	for (i = 0; i < 3; i++)
		c[i] = clay[i] * (light * (i == 0 ? 0.80f : i == 1 ? 0.78f : 0.73f) + sky * (i == 0 ? 0.26f : i == 1 ? 0.29f : 0.34f) + 0.09f) + shine;
}

/* ---------------------------------------------------------------- picture */

static void look(VdbPicture *p, int z_up)
{
	Field *f = p->has_shape ? &p->shape : &p->fire;
	V3 centre, side, corner[8];
	float half = 0, x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, x, y, far;
	int i, pass;
	p->above = z_up ? v3(0, 0, 1) : v3(0, 1, 0);
	side = z_up ? v3(0.55, -0.80, 0.24) : v3(0.55, 0.24, 0.80);
	p->sun = unit(z_up ? v3(-0.45, -0.45, 0.80) : v3(-0.45, 0.80, 0.45));
	for (i = 0; i < 8; i++)
		corner[i] = through((const double (*)[3])f->v.to_world, v3(i & 1 ? f->v.n[0] : 0, i & 2 ? f->v.n[1] : 0, i & 4 ? f->v.n[2] : 0), 1);
	centre = v3((corner[0].x + corner[7].x) / 2, (corner[0].y + corner[7].y) / 2, (corner[0].z + corner[7].z) / 2);
	for (i = 0; i < 8; i++)
	{
		V3 d = add(corner[i], centre, -1);
		float r = sqrtf(dot(d, d));
		if (r > half) half = r;
	}
	p->ahead = unit(v3(-side.x, -side.y, -side.z));
	p->right = unit(cross(p->ahead, p->above));
	p->up = cross(p->right, p->ahead);
	far = half * 4;
	for (pass = 0; pass < 2; pass++)
	{
		p->eye = add(centre, p->ahead, -far);
		x0 = y0 = 1e30f;
		x1 = y1 = -1e30f;
		for (i = 0; i < 8; i++)
		{
			V3 d = add(corner[i], p->eye, -1);
			float z = dot(d, p->ahead);
			x = dot(d, p->right) / z;
			y = dot(d, p->up) / z;
			if (x < x0) x0 = x;
			if (x > x1) x1 = x;
			if (y < y0) y0 = y;
			if (y > y1) y1 = y;
		}
		/* put its middle in the middle */
		centre = add(add(centre, p->right, (x0 + x1) / 2 * far), p->up, (y0 + y1) / 2 * far);
	}
	p->tan_x = (x1 - x0) / 2 * 1.06f;
	p->tan_y = (y1 - y0) / 2 * 1.06f;
	/* about 0.6 million pixels, in a shape that fits what is seen */
	if (p->tan_x < p->tan_y * 0.6f) p->tan_x = p->tan_y * 0.6f;
	if (p->tan_y < p->tan_x * 0.5f) p->tan_y = p->tan_x * 0.5f;
	x = sqrtf(620000 * p->tan_x / p->tan_y);
	p->width = (unsigned int)(x / 2) * 2;
	p->height = (unsigned int)(620000 / x / 2) * 2;
}

/* The range of a fire: programs count in degrees, or from 0 to 1. */
static void fire_range(Field *f)
{
	size_t i, n = (size_t)f->v.n[0] * f->v.n[1] * f->v.n[2], count[256], above = 0, seen = 0;
	float top = 0, base = f->v.background;
	int k;
	memset(count, 0, sizeof(count));
	for (i = 0; i < n; i++)
		if (f->v.v[i] - base > top)
			top = f->v.v[i] - base;
	if (!(top > 0))
		top = 1;
	for (i = 0; i < n; i++)
		if (f->v.v[i] > base)
		{
			k = (int)((f->v.v[i] - base) / top * 255);
			if (k > 2)
			{
				count[k]++;
				above++;
			}
		}
	for (k = 255; k > 8 && seen <= above / 500; k--)
		seen += count[k];
	f->high = base + top * (k + 2) / 255;
	f->low = base + (f->high - base) * 0.12f;
}

int vdb_prepare(const unsigned char *data, size_t size, VdbPicture **out, unsigned int *width, unsigned int *height)
{
	VdbFile f;
	const VdbGrid *shape, *fire;
	VdbKind kind = VDB_FOG;
	VdbPicture *p = NULL;
	int err = vdb_open(&f, data, size), z_up = 0;
	*out = NULL;
	if (!err)
		err = vdb_choose(&f, &shape, &kind, &fire);
	if (!err && !(p = calloc(1, sizeof(*p))))
		err = VDB_ERR_MEMORY;
	if (!err && shape)
	{
		err = vdb_load(&f, shape, kind, MAX_CELLS, &p->shape.v);
		p->has_shape = !err;
		z_up = shape->z_up;
		/* a fire may have died out of a file, or the smoke not be there yet */
		if (err == VDB_ERR_EMPTY && fire)
			err = VDB_OK;
	}
	if (!err && fire)
	{
		err = vdb_load(&f, fire, VDB_FOG, FIRE_CELLS, &p->fire.v);
		p->has_fire = !err;
		z_up |= fire->z_up;
		if (err && p->has_shape && err != VDB_ERR_MEMORY)
			err = VDB_OK;
	}
	if (!err && p->has_shape)
		err = prepare(&p->shape, p->shape.v.kind == VDB_CELLS ? 0.05f : 0);
	if (!err && p->has_fire)
	{
		fire_range(&p->fire);
		err = prepare(&p->fire, p->fire.low);
	}
	vdb_close(&f);
	if (!err)
	{
		look(p, z_up);
		*width = p->width;
		*height = p->height;
		*out = p;
		return VDB_OK;
	}
	vdb_release(p);
	return err;
}

static unsigned char byte(float v)
{
	/* bright lights are held back, then the curve of screens */
	v = v > 0.8f ? 0.8f + 0.2f * (1 - (float)exp((0.8f - v) * 2.5f)) : v;
	v = v <= 0 ? 0 : (float)pow(v, 1 / 2.2f);
	return (unsigned char)(v >= 1 ? 255 : v * 255 + 0.5f);
}

int vdb_draw(VdbPicture *p, unsigned char *rgb)
{
	unsigned int x, y;
	int smoke = !p->has_shape || p->shape.v.kind == VDB_FOG, err, i, k;
	float dim = p->has_fire ? 0.35f : 1;     /* a fire is looked at in the dark */
	if (p->has_shape && smoke && ((err = expose(p)) || (err = light_smoke(p))))
		return err;
	for (y = 0; y < p->height; y++)
		for (x = 0; x < p->width; x++)
		{
			float c[3], sum[3] = {0, 0, 0}, g = (y + 0.5f) / p->height;
			/* four rays for the edges of a surface, one for smoke */
			for (k = 0; k < (smoke ? 1 : 4); k++)
			{
				float dx = smoke ? 0.5f : 0.25f + 0.5f * (k & 1), dy = smoke ? 0.5f : 0.25f + 0.5f * (k >> 1);
				V3 d = ray(p, (x + dx) / p->width * 2 - 1, 1 - (y + dy) / p->height * 2);
				c[0] = (0.030f + 0.035f * g) * dim;
				c[1] = (0.040f + 0.045f * g) * dim;
				c[2] = (0.058f + 0.058f * g) * dim;
				if (smoke)
					/* a start that changes hides the steps */
					smoke_ray(p, d, ((x * 7 + y * 11) * 13 % 32 + 0.5f) / 32, c);
				else
					surface_ray(p, d, c);
				for (i = 0; i < 3; i++)
					sum[i] += c[i];
			}
			for (i = 0; i < 3; i++)
				*rgb++ = byte(sum[i] / (smoke ? 1 : 4));
		}
	return VDB_OK;
}

void vdb_release(VdbPicture *p)
{
	if (!p)
		return;
	vdb_free(&p->shape.v);
	vdb_free(&p->fire.v);
	free(p->shape.full);
	free(p->fire.full);
	free(p->light);
	free(p);
}
