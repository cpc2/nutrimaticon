#include "index.h"
#include "search.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <string>

void PrintAll(SearchDriver* d, bool reversed,
              std::function<bool(std::string const&)> const& keep) {
  // Optional limit on nodes searched (the web interface instead watches the
  // "# count" progress lines and stops reading).
  const char* max_env = getenv("NUTRIMATIC_MAX_NODES");
  const long long max_nodes = max_env ? atoll(max_env) : 0;

  // At the limit, the driver hands over any results it's holding (see
  // SearchDriver::set_lookahead) before the final "# count" line, so a
  // reader that stops at that line still gets them.
  long long count = 0;
  bool stopped = false;
  std::string text;
  for (;;) {
    ++count;
    if (!stopped && max_nodes > 0 && count > max_nodes) {
      d->finish();
      stopped = true;
    }
    if (!stopped && !(count % 100000) && !(max_nodes > 0 && count >= max_nodes)) {
      printf("# %lld\n", count);
      fflush(stdout);
    }
    if (d->step()) {
      if (d->text == NULL) break;
      int len = strlen(d->text);
      while (len > 0 && d->text[len - 1] == ' ') --len;
      text.assign(d->text, len);
      if (reversed) std::reverse(text.begin(), text.end());
      if (!keep) {
        printf("%.8g %s\n", d->score, text.c_str());
      } else if (keep(text)) {
        // (Each at once: deciding takes long enough that a reader would
        // otherwise wait for the next "# count" line.)
        printf("%.8g %s\n", d->score, text.c_str());
        fflush(stdout);
      }
    }
  }
  if (stopped) printf("# %lld\n", max_nodes);
}
