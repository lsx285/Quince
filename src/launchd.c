#include "kern.h"

Msg *launchd_call(Msg *m)
{
    if (trace) {
        tracef("[%u] launchd message %x, %u bytes, %u ports\n", task->pid, m->id, m->size, m->ndesc);
        for (u32 i = 0; i < m->size - 24; i += 16) {
            for (u32 k = i; k < i + 16 && k < m->size - 24; k++) tracef("%02x ", m->body[k]);
            tracef(" ");
            for (u32 k = i; k < i + 16 && k < m->size - 24; k++) tracef("%c", m->body[k] >= 32 && m->body[k] < 127 ? m->body[k] : '.');
            tracef("\n");
        }
    }
    return nullptr;
}
