#include "x86stub.h"
int main(void) {
  static code_t c;
  size_t at = stub_id_token(&c, "TestPlayer");
  char jwt[320];
  local_jwt(jwt, sizeof jwt, "TestPlayer");
  fwrite(c.b + at, 1, c.n - at, stdout);
  fprintf(stderr, "%s", jwt);
  return 0;
}
