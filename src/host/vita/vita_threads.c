/* Thread stacks on the PS Vita.
 *
 * The engine starts its worker threads with std::thread (resource loading, the draw-list
 * builder, the audio mixer, the joystick and file threads). libstdc++ creates those through
 * pthread_create with no attributes, and VitaSDK's pthread then gives each one its default
 * stack of 64 KB (the first core dumps show the threads' stacks 0x10000 apart). The engine's
 * code was written for desktop stacks of a megabyte or more, and an overrun on the Vita does not
 * always fault: it can write into a neighbouring stack and leave a thread waiting forever.
 * The link wraps pthread_create (CMakeLists.txt); a thread created without attributes gets
 * kThreadStack instead. Threads that ask for a size keep it. */
#include <pthread.h>
#include <stddef.h>

enum { kThreadStack = 1024 * 1024 };

int __real_pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*), void* arg);

int __wrap_pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*), void* arg)
{
    if (attr) return __real_pthread_create(thread, attr, start, arg);
    pthread_attr_t sized;
    if (pthread_attr_init(&sized) != 0) return __real_pthread_create(thread, NULL, start, arg);
    pthread_attr_setstacksize(&sized, kThreadStack);
    const int result = __real_pthread_create(thread, &sized, start, arg);
    pthread_attr_destroy(&sized);
    return result;
}
