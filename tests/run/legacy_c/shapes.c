#include "shapes.h"
#include <stdlib.h>

struct counter { int n; };
int shapes_made;
const char *const shapes_author = "C";

int total(const struct total *t) { return (int)t->sum * 2; }
counter *counter_new(int start) {
  counter *c = malloc(sizeof *c);
  c->n = start;
  return c;
}
int counter_step(counter *c) { return ++c->n; }
void counter_free(counter *c) { free(c); }
int visit_all(struct shape *s, visit_fn visit, void *arg) {
  int n = 0;
  for (; s; s = s->next)
    n += visit(s, arg);
  return n;
}
struct shape *shape_add(struct shape *s, const char *name, uint8_t w, short h) {
  s->type = BOX;
  s->color = RED;
  s->corners[1].x = 7;
  s->size.box.w = w;
  s->size.box.h = h;
  s->id = ++shapes_made;
  s->name = name;
  s->grid[1][2] = 9;
  return s;
}
size_t shape_bytes(void) { return sizeof(struct shape); }
int grid_sum(int g[2][3]) {
  int n = 0;
  for (int i = 0; i < 6; i++)
    n = n * 10 + g[i / 3][i % 3];
  return n;
}
int shapes_match(int value, int type) { return value == type; }

size_t shape_bytes_again(void) { return shape_bytes(); }
width_t shape_width(const struct shape *s) { return (width_t)s->size.box.w; }
int visit_or_count(struct shape *first, visit_fn visit) {
  int n = 0;
  for (; first; first = first->next)
    n += visit ? visit(first, &n) : 1;
  return n;
}
