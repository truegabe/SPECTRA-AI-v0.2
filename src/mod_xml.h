#ifndef SPECTRA_MOD_XML_H
#define SPECTRA_MOD_XML_H
#include "env.h"

/* Register the built-in "xml" module namespace.
 *
 * Streaming (SAX-style) parser — never loads the whole document into memory.
 * Designed for 80 GB Wikipedia / Common Crawl dumps.
 *
 * Userdata tag: "xmlstream" -> XmlStream*
 *
 * Element maps returned by xml.next / xml.iter_elements:
 *   { "tag":      str,           -- element name
 *     "attrs":    map<str,str>,  -- attribute key/value pairs
 *     "text":     str,           -- concatenated text nodes (entities decoded)
 *     "children": list<map> }    -- child elements (same structure, recursive)
 */
void modules_register_xml_ns(Env* env);

#endif /* SPECTRA_MOD_XML_H */
