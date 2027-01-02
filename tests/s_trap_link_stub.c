#include "arch/trap.h"

/* Link-only handler stub; no S-mode runtime behavior is exercised. */
ArchSTrapFrame* s_trap_handler(ArchSTrapFrame* frame)
{
        return frame;
}
