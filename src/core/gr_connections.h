// gr_connections.h - walking the connections of a canvas, also inside PlugData
//
// PlugData is built with a Pd whose t_linetraverser has one more field than vanilla's
// (outconnect_path_info), written by linetraverser_start() and linetraverser_next(). Externals are
// compiled with vanilla's headers, so a plain t_linetraverser on the stack is too small there and that
// write destroys whatever lies next to it. Always walk connections with this class.
#ifndef GR_CONNECTIONS_H
#define GR_CONNECTIONS_H

#include "m_pd.h"
#include "g_canvas.h"

namespace gramsci {

class Connections {
public:
    explicit Connections(t_canvas* canvas) { linetraverser_start(&storage_.traverser, canvas); }

    // the next connection; nullptr after the last one
    const t_linetraverser* next() {
        return linetraverser_next(&storage_.traverser) ? &storage_.traverser : nullptr;
    }

private:
    union {
        t_linetraverser traverser;
        // room for the fields that a build of Pd may have beyond vanilla's
        void* room[sizeof(t_linetraverser) / sizeof(void*) + 8];
    } storage_;
};

}  // namespace gramsci

#endif
