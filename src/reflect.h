#ifndef LAB_REFLECT_H
#define LAB_REFLECT_H

/* Serve the reflector protocol on the UDP ports named in argv. Never returns
 * on success; returns a process exit status on a startup error. */
int reflect_run(const char *prog, int argc, char **argv);

#endif
