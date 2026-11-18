#include "index.h"
#include "search.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <string>

void PrintAll(SearchDriver* d, bool reversed) {
  // Optional limit on nodes searched (the web interface instead watches the
  // "# count" progress lines and stops reading).
  const char* max_env = getenv("NUTRIMATIC_MAX_NODES");
  const long long max_nodes = max_env ? atoll(max_env) : 0;

  long long count = 0;
  std::string text;
  for (;;) {
    if (!(++count % 100000)) {
      printf("# %lld\n", count);
      fflush(stdout);
    }
    if (max_nodes > 0 && count > max_nodes) break;
    if (d->step()) {
      if (d->text == NULL) break;
      int len = strlen(d->text);
      while (len > 0 && d->text[len - 1] == ' ') --len;
      if (reversed) {
        text.assign(d->text, len);
        std::reverse(text.begin(), text.end());
        printf("%.8g %s\n", d->score, text.c_str());
      } else {
        printf("%.8g %.*s\n", d->score, len, d->text);
      }
    }
  }
}
