#pragma once

// The record consumers' instance stream view, read at their draws for the pass capacity (lod_stream.cpp).
void lod_stream_register();
// Puts the original IASetVertexBuffers back; with `events` also unregisters (not at process exit).
void lod_stream_unregister(bool events);
