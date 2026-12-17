/* Exit codes of uc2-run that other programs act on. The launcher includes
 * this header (launcher/src/AutoRebuild.cpp), so the number lives in one
 * place. The full list is in `uc2-run --help`. */
#ifndef UC2RT_EXIT_CODES_H
#define UC2RT_EXIT_CODES_H

/* The lifted game jumped to code discovery had not found: the address was
 * appended to <data-dir>/build/hints.txt, and building the game again with
 * it lets the run get further. */
#define UC2RT_EXIT_INDIRECT_MISS 71

#endif
