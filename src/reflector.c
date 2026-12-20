/* bin/reflector: the commander's reflector. The same loop is also available
 * on any device as `lab-agent reflect`. */
#include "reflect.h"

int main(int argc, char **argv)
{
    return reflect_run("reflector", argc - 1, argv + 1);
}
