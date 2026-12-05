#ifndef SESSION_TESTS_H
#define SESSION_TESTS_H

#ifdef __cplusplus
extern "C" {
#endif

/* Runs whole sessions against the receiver over loopback. Exits the process
 * with a message on the first failed check; returns 0 otherwise. */
int run_session_tests(void);

#ifdef __cplusplus
}
#endif

#endif
