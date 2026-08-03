#include <stdio.h>
#include <string.h>

volatile int watched_value = 41;

static void trigger_access_violation(void)
{
    volatile int *invalid = (volatile int *)1;
    *invalid = 0xC0DEC0DE;
}

static void trigger_divide_by_zero(void)
{
    volatile int numerator = 1;
    volatile int denominator = 0;
    printf("%d\n", numerator / denominator);
}

__declspec(noinline) static void hit_target(int value)
{
    printf("[exception-demo] hit=%d\n", value);
}

__declspec(noinline) static void trigger_memory_write(volatile int *value)
{
    *value += 1;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "access";
    printf("[exception-demo] mode=%s\n", mode);
    if(strcmp(mode, "hits") == 0) {
        hit_target(1);
        hit_target(2);
        hit_target(3);
        return 0;
    }
    if(strcmp(mode, "memory") == 0) {
        trigger_memory_write(&watched_value);
        printf("[exception-demo] memory=%d\n", watched_value);
        return 0;
    }
    if(strcmp(mode, "divide") == 0)
        trigger_divide_by_zero();
    else
        trigger_access_violation();
    return 0;
}
