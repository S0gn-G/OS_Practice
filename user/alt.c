#include "kernel/types.h"
#include "user/user.h"

// NOTE: the build embeds this as a flat binary and kexec() starts it at
// offset 0, so main() must be the first function in this file.  The run()
// helper is inlined below for that reason.
int main(void) {
  int pid = fork();
  if (pid == 0) {
    char c = 'A';
    for (int i = 0; i < 40; i++) {
      for (volatile int d = 0; d < 20000000; d++)
        ;
      write(1, &c, 1);
    }
    exit(0);
  }

  pid = fork();
  if (pid == 0) {
    char c = 'B';
    for (int i = 0; i < 40; i++) {
      for (volatile int d = 0; d < 20000000; d++)
        ;
      write(1, &c, 1);
    }
    exit(0);
  }

  wait(0);
  wait(0);
  printf("\nalt done\n");
  exit(0);
}
