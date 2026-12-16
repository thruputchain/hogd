// A specification that exercises every construct the compiler supports.

namespace x23test {

const kMaxNames = 3;
const SMALL_LIMIT = 5;

enum Color {
  RED = 0,
  kGreen = 1,
  BLUE = -2
};

typedef opaque Hash[4];
typedef opaque Blob<8>;
typedef string Name<SMALL_LIMIT>;
typedef unsigned hyper Counter;
typedef int Numbers<kMaxNames>;

struct Point {
  int x;
  int y;
};

struct Everything {
  bool flag;
  unsigned int u32;
  hyper i64;
  unsigned hyper u64;
  Color color;
  Hash hash;
  opaque three[3];
  Blob blob;
  Name name;
  Point *maybe_point;
  Point pair[2];
  Point points<>;
  Numbers numbers;
  float f;
  double d;
  int type;
};

union Shape switch (Color kind) {
case RED:
  Point origin;
case kGreen:
case BLUE:
  unsigned int radius;
default:
  void;
};

union Strict switch (int v) {
case 0:
  void;
case 7:
  hyper big;
};

union Flagged switch (bool present) {
case TRUE:
  Name name;
case FALSE:
  void;
};

// Recursive through an optional pointer.
struct Chain {
  int value;
  Chain *next;
};

// Recursive through a vector inside a union.
union Tree switch (unsigned int tag) {
case 0:
  int leaf;
case 1:
  Tree children<>;
};

struct Outer {
  int id;
  union switch (int v) {
  case 1:
    struct {
      int a;
      int b;
    } both;
  default:
    void;
  } inner;
};

typedef Point PointBatch<>;

program Calc {
  version Calc1 {
    void calc_null(void) = 0;
    int calc_add(int, int) = 1;
    Point calc_scale(Point, int) = 2;
    Name calc_echo(Name) = 3;
    int calc_fail(void) = 4;
    hyper calc_slow(hyper) = 5;
    PointBatch calc_many(unsigned int) = 6;
  } = 1;
  version Calc2 {
    void calc_null(void) = 0;
  } = 2;
} = 0x20000099;

}
