// Host test for the attach publication policy: a requested persistence mode that cannot honour its
// store must leave the Data volume unpublished, so a refusal can never be mistaken for volatile data.
#include <cassert>
#include <cstdio>
#include "../PersistOverlay.h"
using namespace persist;

static AttachFacts facts (unsigned mode, Open overlay)
{
  return AttachFacts { mode, true, true, true, true, overlay };
}

int main ()
{
  assert (attachPublishes ({ 0, false, false, false, false, Open::Failed }));
  assert (!attachPublishes ({ 1, false, true, true, true, Open::Blank }));
  assert (!attachPublishes ({ 1, true, false, true, true, Open::Blank }));
  assert (!attachPublishes ({ 1, true, true, false, true, Open::Blank }));
  assert (!attachPublishes ({ 1, true, true, true, false, Open::Resumed }));
  assert (!attachPublishes (facts (1, Open::Failed)));
  assert (attachPublishes (facts (1, Open::Blank)));      // read-only survey of an untouched seed
  assert (attachPublishes (facts (1, Open::Resumed)));
  assert (!attachPublishes (facts (2, Open::Blank)));     // initialization needs a fresh header
  assert (!attachPublishes (facts (2, Open::Failed)));
  assert (attachPublishes (facts (2, Open::Fresh)));
  assert (attachPublishes (facts (2, Open::Resumed)));
  assert (!attachPublishes (facts (3, Open::Blank)));     // resume needs the matching header
  assert (!attachPublishes (facts (3, Open::Failed)));
  assert (attachPublishes (facts (3, Open::Resumed)));
  assert (!attachPublishes ({ 3, true, true, true, false, Open::Resumed }));
  puts ("PASS: attach policy refuses every incomplete mode and publishes only complete opens");
  return 0;
}
