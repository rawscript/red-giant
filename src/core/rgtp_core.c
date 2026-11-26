/**
 * @file rgtp_core.c
 * @brief Core RGTP served-client tracking with thread-safe globals.
 */

#include "rgtp/rgtp.h"
#include "rgtp_alloc_internal.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#else
#  include <arpa/inet.h>
#  include <sys/socket.h>
#  include <pthread.h>
#endif

/* ── served_list - protected by mutex ──────────────────────────────────── */
#ifdef _WIN32
static CRITICAL_SECTION s_served_mutex_instance;
static CRITICAL_SECTION* s_served_mutex = NULL;

static CRITICAL_SECTION* get_served_mutex(void)
{
    if (s_served_mutex == NULL) {
        CRITICAL_SECTION* expected = NULL;
        if (InterlockedCompareExchangePointer((void**)&s_served_mutex,
                                              &s_served_mutex_instance,
                                              expected) == expected) {
            InitializeCriticalSection(&s_served_mutex_instance);
        }
    }
    return s_served_mutex;
}
#else
static pthread_mutex_t s_served_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

typedef struct served_client {
    struct sockaddr_in addr;
    struct served_client* next;
} served_client_t;

static served_client_t* served_list = NULL;

/* ── served_list functions (thread-safe) ────────────────────────────────── */

int rgtp_already_served(const struct sockaddr_in* client)
{
    if (!client) return 0;

#ifdef _WIN32
    CRITICAL_SECTION* mtx = get_served_mutex();
    if (!mtx) return 0;
    EnterCriticalSection(mtx);
#else
    pthread_mutex_lock(&s_served_mutex);
#endif

    served_client_t* cur = served_list;
    while (cur) {
        if (memcmp(&cur->addr, client, sizeof(*client)) == 0) {
#ifdef _WIN32
            LeaveCriticalSection(mtx);
#else
            pthread_mutex_unlock(&s_served_mutex);
#endif
            return 1;
        }
        cur = cur->next;
    }

#ifdef _WIN32
    LeaveCriticalSection(mtx);
#else
    pthread_mutex_unlock(&s_served_mutex);
#endif
    return 0;
}

void rgtp_mark_served(const struct sockaddr_in* client)
{
    if (!client) return;

#ifdef _WIN32
    CRITICAL_SECTION* mtx = get_served_mutex();
    if (!mtx) return;
    EnterCriticalSection(mtx);
#else
    pthread_mutex_lock(&s_served_mutex);
#endif

    served_client_t* node = (served_client_t*)rgtp_calloc(1, sizeof(served_client_t));
    if (node) {
        node->addr = *client;
        node->next = served_list;
        served_list = node;
    }

#ifdef _WIN32
    LeaveCriticalSection(mtx);
#else
    pthread_mutex_unlock(&s_served_mutex);
#endif
}

void rgtp_served_list_cleanup(void)
{
#ifdef _WIN32
    CRITICAL_SECTION* mtx = get_served_mutex();
    if (!mtx) return;
    EnterCriticalSection(mtx);
#else
    pthread_mutex_lock(&s_served_mutex);
#endif

    served_client_t* cur = served_list;
    while (cur) {
        served_client_t* next = cur->next;
        rgtp_free(cur);
        cur = next;
    }
    served_list = NULL;

#ifdef _WIN32
    LeaveCriticalSection(mtx);
#else
    pthread_mutex_unlock(&s_served_mutex);
#endif
}