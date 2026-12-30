#include <stdio.h>
#include <string.h>
#include "mymalloc.h"



void *alloc_bytes(size_t num_bytes){
    if (num_bytes == 0){
        fprintf(stderr, "alloc_bytes: size must be greater than 0\n");
        exit(EXIT_FAILURE);
    }

    char *ptr = NULL;
    ptr = malloc(num_bytes);
    if (!ptr){
        perror("alloc_bytes");
        fprintf(stderr, "alloc_bytes(%zu) failed \n", num_bytes);
        exit(EXIT_FAILURE);
    }

    memset(ptr, 'a',num_bytes);
    ptr[num_bytes-1] = '\0';
    return ptr;

}