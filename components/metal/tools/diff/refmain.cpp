// main of a reference program: diffref.py generates diff_init and diff_lane in LLVM IR from the module being run
#include <stdio.h>
extern "C" {
void* rt_case_load(const char* path);
void rt_run_grid(void* c, void (*lane)(void* ctx, int x, int y, int lane, void* user), void* user);
void diff_init(void* ctx);
void diff_lane(void* ctx, int x, int y, int lane, void* user);
void* rt_ctx = nullptr;
}
int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: ref CASE\n"); return 2; }
    void* c = rt_case_load(argv[1]);
    rt_ctx = c;
    diff_init(c);
    rt_run_grid(c, diff_lane, nullptr);
    return 0;
}
