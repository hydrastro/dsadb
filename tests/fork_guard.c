/* Linked only by test-fork-guard. Simulate a host refusing registration
 * without touching the runtime or requiring a resource-starved machine. */
#include <errno.h>

int __wrap_pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void));

int __wrap_pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void))
{
    (void)prepare;
    (void)parent;
    (void)child;
    return ENOMEM;
}
