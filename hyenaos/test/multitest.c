#include <stdio.h>
extern int foo_add(int, int);
extern const char *foo_name(void);
int main(void) {
    printf("multi-lib dynamic: %s foo_add(20,22)=%d\n", foo_name(), foo_add(20,22));
    return 0;
}
