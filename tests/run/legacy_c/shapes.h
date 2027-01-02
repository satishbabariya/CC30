/* A C library: shapes.c is compiled next to main.c30. */
#ifndef SHAPES_H
#define SHAPES_H
#include <stddef.h>
#include <stdint.h>

#define MAX_SHAPES 16
#define SHAPES_MASK (MAX_SHAPES - 1)
#define SHAPES_BIG 0x123456789LL
#define SHAPES_NAME "shapes"
#define SHAPES_SCALE 1.5
#define SHAPES_LOWEST INT64_MIN
#define SQUARE(x) ((x) * (x))

enum kind { CIRCLE, BOX = 5, LINE };
typedef enum { RED = -1, GREEN } color_t;

typedef struct point { int x, y; } point_t;

struct shape {
  enum kind type;
  color_t color;
  point_t corners[2];
  union {
    double radius;
    struct { short w, h; } box;
  } size;
  union { int id; unsigned raw; };
  const char *name;
  struct shape *next;
  int grid[2][3];
};

/* The same name for a struct and a function. */
struct total { long sum; };
int total(const struct total *t);

typedef struct counter counter; /* only known to shapes.c */
counter *counter_new(int start);
int counter_step(counter *c);
void counter_free(counter *c);

typedef int (*visit_fn)(struct shape *s, void *arg);
int visit_all(struct shape *first, visit_fn visit, void *arg);

struct shape *shape_add(struct shape *s, const char *name, uint8_t w, short h);
size_t shape_bytes(void);
int grid_sum(int grid[2][3]);
typedef unsigned short width_t;
typedef unsigned char bytes_t[16];
size_t shape_bytes_again(void);
width_t shape_width(const struct shape *s);
int visit_or_count(struct shape *first, visit_fn visit_or_null);
extern int shapes_made;
extern const char *const shapes_author;
int shapes_match(int value, int type) __asm__("shapes_match_v2");
#define shapes_writer shapes_author
#define shapes_is shapes_match
#define shapes_first shapes_second // means shapes_match, not the function that follows
int shapes_second(int value, int type);
#define shapes_second shapes_match
static inline int shapes_half(int v) { return v / 2; }

#endif
