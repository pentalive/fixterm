#include <stdio.h>

int main(int argc, char ** argv) {
  argc = argc;
  argv = argv;
  for (int i=1; i< 200; i++) {
    printf(" BigOutput says HI, line %04d \n ",i);
  }
  return(0);
}
