// src/core/message.cpp — wire (de)serialization for messages.
#include "dd/core/message.hpp"
#include "dd/core/json.hpp"

#include <cstddef>
#include <utility>

namespace dd {
namespace core {

// A marker may only lift into an image when the payload could plausibly be
// one: the mime looks like a mime type, and the payload is pure base64 of a
// length no real image is below (the smallest container view_image accepts
// base64s to ~90 characters). Source comments quote the marker format with
// placeholders — a grep of such a file used to ship "<base64>" as the
// payload: 8 bytes, first byte 0x3c, which a vision-capable server rejects
// with a 400 that then sticks in the wire until the session ends. The gate is
// deliberately conservative: view_image's own payloads are hundreds of
// kilobytes of [A-Za-z0-9+/=]; nothing legitimate fails this.
static bool plausible_image(const std::string& mime, const std::string& b64) {
    if (mime.empty() || mime.find('/') == std::string::npos) return false;
    if (b64.size() < 16) return false;
    for (char c : b64) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        c == '+' || c == '/' || c == '=';
        if (!ok) return false;
    }
    return true;
}

Json message_to_json(const Message& m) {
    Json o = json_obj();
    obj_set(o, "role", json_str(m.role));
    // Only shippable images decide the shape: a message whose images are all
    // junk (doc placeholders lifted by an older build) serializes as plain
    // text, so a vision-capable server never sees a payload it would 400 on.
    bool shippable = false;
    for (const auto& img : m.images) shippable |= plausible_image(img.mime, img.b64);
    if (shippable) {
        // Multimodal content: the OpenAI Chat-Completions form puts the parts
        // in a list when the message carries images. The text part comes first,
        // unchanged, so everything that reads the transcript as text sees the
        // same words it always has; the image parts ride under it.
        Json parts = json_arr();
        if (!m.content.empty()) {
            Json part = json_obj();
            obj_set(part, "type", json_str("text"));
            obj_set(part, "text", json_str(m.content));
            arr_push(parts, part);
        }
        for (const auto& img : m.images) {
            if (!plausible_image(img.mime, img.b64)) continue;
            Json part = json_obj();
            obj_set(part, "type", json_str("image_url"));
            Json url = json_obj();
            obj_set(url, "url", json_str("data:" + img.mime + ";base64," + img.b64));
            obj_set(part, "image_url", url);
            arr_push(parts, part);
        }
        obj_set(o, "content", parts);
    } else {
        obj_set(o, "content", json_str(m.content));
    }
    if (!m.tool_calls.empty()) {
        Json arr = json_arr();
        for (const auto& tc : m.tool_calls) {
            Json fn = json_obj();
            obj_set(fn, "name", json_str(tc.name));
            obj_set(fn, "arguments", json_str(tc.arguments));
            Json entry = json_obj();
            obj_set(entry, "id", json_str(tc.id));
            obj_set(entry, "type", json_str("function"));
            obj_set(entry, "function", fn);
            arr_push(arr, entry);
        }
        obj_set(o, "tool_calls", arr);
    }
    if (!m.tool_call_id.empty()) obj_set(o, "tool_call_id", json_str(m.tool_call_id));
    if (!m.name.empty()) obj_set(o, "name", json_str(m.name));
    if (!m.finish_reason.empty()) obj_set(o, "finish_reason", json_str(m.finish_reason));
    if (!m.reasoning.empty()) obj_set(o, "reasoning", json_str(m.reasoning));
    return o;
}

Message message_from_json(const Json& j) {
    Message m;
    if (j.type != Json::Obj) return m;
    if (const Json* c = json_get(j, "content")) {
        if (c->type == Json::Str) {
            m.content = c->str;
        } else if (c->type == Json::Arr) {
            // Multimodal back: text parts concatenate in order, image_url
            // parts (data: URIs) come home into `images` — the wire is
            // round-trip honest, replaying a multimodal transcript keeps
            // its pictures. The digest is not recomputed here; the text
            // that names the image lives in the text part.
            for (const auto& ep : c->arr) {
                const Json& part = *ep;
                if (part.type != Json::Obj) continue;
                const Json* t = json_get(part, "type");
                const std::string type = (t && t->type == Json::Str) ? t->str : "";
                if (type == "text" || (json_get(part, "text") && type.empty())) {
                    if (const Json* tx = json_get(part, "text"))
                        if (tx->type == Json::Str) m.content += tx->str;
                } else if (const Json* iu = json_get(part, "image_url")) {
                    if (iu->type != Json::Obj) continue;
                    const Json* u = json_get(*iu, "url");
                    if (!u || u->type != Json::Str) continue;
                    ImageRef ir;
                    const std::string uri = u->str;
                    const std::size_t semi = uri.find(';');
                    const std::size_t comma = uri.find(',');
                    if (uri.rfind("data:", 0) == 0 && semi != std::string::npos && comma != std::string::npos && semi < comma)
                        ir.mime = uri.substr(5, semi - 5);
                    if (comma != std::string::npos) ir.b64 = uri.substr(comma + 1);
                    if (!ir.b64.empty()) m.images.push_back(std::move(ir));
                }
            }
        } else if (c->type == Json::Null) {
            m.content = "";
        } else {
            m.content = json_dump(*c);
        }
    }
    if (const Json* tcid = json_get(j, "tool_call_id"))
        m.tool_call_id = tcid->type == Json::Str ? tcid->str : "";
    if (const Json* nm = json_get(j, "name")) m.name = nm->type == Json::Str ? nm->str : "";
    if (const Json* fr = json_get(j, "finish_reason"))
        m.finish_reason = fr->type == Json::Str ? fr->str : "";
    if (const Json* rs = json_get(j, "reasoning"))
        m.reasoning = rs->type == Json::Str ? rs->str : "";
    if (const Json* tcs = json_get(j, "tool_calls")) {
        if (tcs->type == Json::Arr) {
            for (const auto& esp : tcs->arr) {
                const Json& e = *esp;
                if (e.type != Json::Obj) continue;
                ToolCall tc;
                if (const Json* id = json_get(e, "id")) tc.id = id->type == Json::Str ? id->str : "";
                const Json* fn = json_get(e, "function");
                if (!fn) {
                    // Some wire forms put name/arguments flat on the entry.
                    if (const Json* n = json_get(e, "name")) tc.name = n->type == Json::Str ? n->str : "";
                    if (const Json* a = json_get(e, "arguments"))
                        tc.arguments = a->type == Json::Str ? a->str : json_dump(*a);
                } else if (fn->type == Json::Obj) {
                    if (const Json* n = json_get(*fn, "name")) tc.name = n->type == Json::Str ? n->str : "";
                    if (const Json* a = json_get(*fn, "arguments"))
                        tc.arguments = a->type == Json::Str ? a->str : json_dump(*a);
                }
                m.tool_calls.push_back(tc);
            }
        }
    }
    return m;
}

std::size_t collapse_system_messages(std::vector<Message>& msgs) {
    // Already the shape every template accepts: one system message, in front. The common case,
    // and it must not disturb a byte — the prefix the server has cached is this list.
    std::size_t systems = 0;
    bool        head_is_system = false;
    for (std::size_t i = 0; i < msgs.size(); ++i) {
        if (msgs[i].role != "system") continue;
        ++systems;
        if (i == 0) head_is_system = true;
    }
    if (systems == 0) return 0;
    if (systems == 1 && head_is_system) return 0;

    std::string merged;
    for (const Message& m : msgs) {
        if (m.role != "system") continue;
        if (!merged.empty() && !m.content.empty()) merged += "\n\n";
        merged += m.content;
    }
    std::size_t removed = 0;
    std::vector<Message> out;
    out.reserve(msgs.size());
    for (Message& m : msgs) {
        if (m.role != "system") { out.push_back(std::move(m)); continue; }
        ++removed;
    }
    Message head;
    head.role = "system";
    head.content = std::move(merged);
    out.insert(out.begin(), std::move(head));
    msgs = std::move(out);
    return removed;
}

// See the declaration's comment: tool-result payloads ride the message, not
// the text. An unterminated marker is left alone — malformed tool text must
// never swallow content on either side of it. A terminated marker whose spec
// cannot be an image (placeholder payloads quoted in source comments) is left
// alone too: it is text, not a marker.
void extract_tool_images(Message& m) {
    const std::string head = "[[IMAGE ";
    for (std::size_t p = 0;;) {
        const std::size_t b = m.content.find(head, p);
        if (b == std::string::npos) break;
        const std::size_t e = m.content.find("]]", b + head.size());
        if (e == std::string::npos) break;
        const std::string spec = m.content.substr(b + head.size(), e - b - head.size());
        const std::size_t s1 = spec.find(' ');
        const std::size_t s2 = s1 == std::string::npos ? s1 : spec.find(' ', s1 + 1);
        if (s1 != std::string::npos && s2 != std::string::npos) {
            ImageRef ir;
            ir.digest = spec.substr(0, s1);
            ir.mime = spec.substr(s1 + 1, s2 - s1 - 1);
            ir.b64 = spec.substr(s2 + 1);
            if (plausible_image(ir.mime, ir.b64)) {
                m.images.push_back(std::move(ir));
                m.content.erase(b, (e + 2) - b);
                p = b;
                continue;
            }
        }
        p = e + 2;   // not an image: the text stays, and the scan moves on past it
    }
}

std::size_t drop_image_parts(std::vector<Message>& msgs) {
    std::size_t dropped = 0;
    for (Message& m : msgs) {
        if (m.images.empty()) continue;
        // Only the parts the wire would have shipped count as dropped; junk (doc placeholders
        // an older build lifted) was never on the wire and gets no marker.
        std::size_t shippable = 0;
        for (const ImageRef& img : m.images)
            if (plausible_image(img.mime, img.b64)) ++shippable;
        dropped += shippable;
        m.images.clear();
        if (shippable > 0)
            m.content += "\n\n[" + std::to_string(shippable) + " image part(s) omitted: this server has no vision; "
                         "the digest in the text above still names the file.]\n";
    }
    return dropped;
}

}  // namespace core
}  // namespace dd
