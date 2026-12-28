/* SPDX-License-Identifier: MIT
 *
 * Numbers in the arguments of a check.
 */
#ifndef NVK_HOST_ARGUMENTS_H
#define NVK_HOST_ARGUMENTS_H

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

/* How often a check does something: the argument at this place, or a default
 * if there is none.  A check which does nothing must not pass, so anything but
 * a positive number ends the program.
 */
static inline unsigned
host_count(int argc, char **argv, int place, unsigned otherwise)
{
   if (argc <= place)
      return otherwise;
   const char *text = argv[place];
   char *end;
   const unsigned long long n = strtoull(text, &end, 10);
   if (text[0] < '0' || text[0] > '9' || *end || !n || n > UINT_MAX) {
      fprintf(stderr, "expected a positive number instead of \"%s\"\n", text);
      exit(2);
   }
   return (unsigned)n;
}

#endif
