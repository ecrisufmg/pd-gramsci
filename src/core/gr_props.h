/**
 * @file gr_props.h
 * @brief Native properties panel (macOS / AppKit) for PlugData
 *
 * PlugData 0.9.3 has no Inspector for externals and does not run Tcl. Since the external lives inside
 * the process, it opens its own AppKit panel with the same fields as the Vanilla dialog.
 * The specification is the one of the Tcl dialog: items separated by '^', fields by '~'
 * (type~label~method~initial~min~max~options), combo options separated by '`'.
 *
 * The callback runs on the main interface thread and is called with the internal lock held:
 * close() only returns once no callback is in progress for the key.
 * Other platforms: no-ops.
 */
#ifndef GR_PROPS_H
#define GR_PROPS_H

namespace gr_props {
typedef void (*Callback)(void* ctx, const char* kind, const char* method, const char* value);
#ifdef __APPLE__
void open(void* key, const char* title, const char* spec, Callback cb);
void close(void* key);
bool isOpen(void* key);
#else
inline void open(void*, const char*, const char*, Callback) {}
inline void close(void*) {}
inline bool isOpen(void*) { return false; }
#endif
}

#endif
