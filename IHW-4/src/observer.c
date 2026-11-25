#include "common.h"
#include <stdio.h>
int main(int argc, char **argv)
{
    if (argc != 3) {
        dprintf(2, "Использование: %s IP PORT\n", argv[0]); return 2;
    }
    return run_client(argv[1], argv[2], "HELLO O 0", 1);
}
