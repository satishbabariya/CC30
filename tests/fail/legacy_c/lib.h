#include <stdarg.h>
struct packed { char c; int i; } __attribute__((packed));
struct bits { unsigned low : 4; };
struct pair { long a, b; };
struct pair make_pair(void);
long double precise(long double v);
#define TWICE(x) ((x) * 2)
#define WORDS "a" "b"
#define unusual ((void *)4)
typedef unsigned flags_t;
typedef struct pair pair_alias;
struct bits *get_bits(void);
static inline int helper(void) { return 1; }
int plain(int v);
extern int level;
#define shared_limit 1
