#include "common.h"
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv)
{
    int id;
    if (argc != 5 || parse_number(argv[4], 1, MAX_PASSENGERS, &id) ||
        (strcmp(argv[3], "lift") && strcmp(argv[3], "passenger"))) {
        dprintf(2, "Использование: %s IP PORT lift|passenger ID\n", argv[0]);
        return 2;
    }
    return run_client(argv[1], argv[2], argv[3][0] == 'l' ? 'L' : 'P', id);
}
