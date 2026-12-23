#include "qwen4/video_guard.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qwen4 {

namespace {

uint16_t read_be16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t read_be64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | p[i];
    }
    return v;
}

bool tag_eq(const uint8_t* p, const char tag[4]) {
    return p[0] == static_cast<uint8_t>(tag[0]) &&
           p[1] == static_cast<uint8_t>(tag[1]) &&
           p[2] == static_cast<uint8_t>(tag[2]) &&
           p[3] == static_cast<uint8_t>(tag[3]);
}

struct Mp4TrackInfo {
    bool is_video = false;
    int tkhd_w = 0;
    int tkhd_h = 0;
    int stsd_w = 0;
    int stsd_h = 0;
    uint32_t timescale = 0;
    uint64_t duration = 0;
    uint64_t stts_samples = 0;
    uint64_t stts_delta = 0;
};

struct Mp4Context {
    double movie_duration_s = 0.0;
    std::vector<Mp4TrackInfo> tracks;
};

bool next_mp4_box(const uint8_t* data,
                  size_t end,
                  size_t& cursor,
                  uint8_t type_out[4],
                  size_t& payload_off,
                  size_t& payload_end) {
    if (cursor + 8 > end) return false;
    uint64_t box_size = read_be32(data + cursor);
    std::memcpy(type_out, data + cursor + 4, 4);
    size_t hdr_len = 8;
    if (box_size == 1) {
        if (cursor + 16 > end) return false;
        box_size = read_be64(data + cursor + 8);
        hdr_len = 16;
    } else if (box_size == 0) {
        box_size = end - cursor;
    }
    if (box_size < hdr_len || cursor + box_size > end) return false;
    payload_off = cursor + hdr_len;
    payload_end = cursor + static_cast<size_t>(box_size);
    cursor = payload_end;
    return true;
}

void parse_mp4_stbl(const uint8_t* data, size_t off, size_t end, Mp4TrackInfo& tr) {
    size_t cur = off;
    uint8_t btype[4];
    size_t poff = 0, pend = 0;
    while (next_mp4_box(data, end, cur, btype, poff, pend)) {
        const size_t plen = pend - poff;
        if (tag_eq(btype, "stsd") && plen >= 8) {
            const uint32_t count = read_be32(data + poff + 4);
            if (count >= 1 && plen >= 8 + 34) {
                const size_t entry_off = poff + 8;
                const uint32_t entry_sz = read_be32(data + entry_off);
                if (entry_sz >= 36 && entry_off + 36 <= pend) {
                    const int w = read_be16(data + entry_off + 32);
                    const int h = read_be16(data + entry_off + 34);
                    if (w > 0 && h > 0) {
                        tr.stsd_w = w;
                        tr.stsd_h = h;
                    }
                }
            }
        } else if (tag_eq(btype, "stts") && plen >= 8) {
            const uint32_t count = read_be32(data + poff + 4);
            const size_t max_entries = (plen - 8) / 8;
            const size_t n = std::min<size_t>(count, max_entries);
            for (size_t i = 0; i < n; ++i) {
                const uint32_t sc = read_be32(data + poff + 8 + i * 8);
                const uint32_t sd = read_be32(data + poff + 12 + i * 8);
                tr.stts_samples += sc;
                tr.stts_delta += static_cast<uint64_t>(sc) * static_cast<uint64_t>(sd);
            }
        }
    }
}

void parse_mp4_minf(const uint8_t* data, size_t off, size_t end, Mp4TrackInfo& tr) {
    size_t cur = off;
    uint8_t btype[4];
    size_t poff = 0, pend = 0;
    while (next_mp4_box(data, end, cur, btype, poff, pend)) {
        if (tag_eq(btype, "stbl")) {
            parse_mp4_stbl(data, poff, pend, tr);
        }
    }
}

void parse_mp4_mdia(const uint8_t* data, size_t off, size_t end, Mp4TrackInfo& tr) {
    size_t cur = off;
    uint8_t btype[4];
    size_t poff = 0, pend = 0;
    while (next_mp4_box(data, end, cur, btype, poff, pend)) {
        const size_t plen = pend - poff;
        if (tag_eq(btype, "hdlr") && plen >= 12) {
            if (tag_eq(data + poff + 8, "vide")) {
                tr.is_video = true;
            }
        } else if (tag_eq(btype, "mdhd") && plen >= 20) {
            const uint8_t ver = data[poff];
            if (ver == 0 && plen >= 20) {
                tr.timescale = read_be32(data + poff + 12);
                tr.duration = read_be32(data + poff + 16);
            } else if (ver == 1 && plen >= 32) {
                tr.timescale = read_be32(data + poff + 20);
                tr.duration = read_be64(data + poff + 24);
            }
        } else if (tag_eq(btype, "minf")) {
            parse_mp4_minf(data, poff, pend, tr);
        }
    }
}

void parse_mp4_trak(const uint8_t* data, size_t off, size_t end, Mp4Context& ctx) {
    Mp4TrackInfo tr;
    size_t cur = off;
    uint8_t btype[4];
    size_t poff = 0, pend = 0;
    while (next_mp4_box(data, end, cur, btype, poff, pend)) {
        const size_t plen = pend - poff;
        if (tag_eq(btype, "tkhd") && plen >= 84) {
            const uint8_t ver = data[poff];
            if (ver == 0 && plen >= 84) {
                tr.tkhd_w = static_cast<int>(read_be32(data + poff + 76) >> 16);
                tr.tkhd_h = static_cast<int>(read_be32(data + poff + 80) >> 16);
            } else if (ver == 1 && plen >= 96) {
                tr.tkhd_w = static_cast<int>(read_be32(data + poff + 88) >> 16);
                tr.tkhd_h = static_cast<int>(read_be32(data + poff + 92) >> 16);
            }
        } else if (tag_eq(btype, "mdia")) {
            parse_mp4_mdia(data, poff, pend, tr);
        }
    }
    if (tr.is_video) {
        ctx.tracks.push_back(tr);
    }
}

void parse_mp4_moov(const uint8_t* data, size_t off, size_t end, Mp4Context& ctx) {
    size_t cur = off;
    uint8_t btype[4];
    size_t poff = 0, pend = 0;
    while (next_mp4_box(data, end, cur, btype, poff, pend)) {
        const size_t plen = pend - poff;
        if (tag_eq(btype, "mvhd") && plen >= 20) {
            const uint8_t ver = data[poff];
            uint32_t ts = 0;
            uint64_t dur = 0;
            if (ver == 0 && plen >= 20) {
                ts = read_be32(data + poff + 12);
                dur = read_be32(data + poff + 16);
            } else if (ver == 1 && plen >= 32) {
                ts = read_be32(data + poff + 20);
                dur = read_be64(data + poff + 24);
            }
            if (ts > 0 && dur > 0) {
                ctx.movie_duration_s = static_cast<double>(dur) / static_cast<double>(ts);
            }
        } else if (tag_eq(btype, "trak")) {
            parse_mp4_trak(data, poff, pend, ctx);
        }
    }
}

bool try_probe_mp4(const std::vector<uint8_t>& bytes, VideoProbeResult& out) {
    if (bytes.size() < 12) return false;
    const uint8_t* data = bytes.data();
    if (!tag_eq(data + 4, "ftyp") && !tag_eq(data + 4, "moov") &&
        !tag_eq(data + 4, "mdat") && !tag_eq(data + 4, "wide") && !tag_eq(data + 4, "free")) {
        return false;
    }
    Mp4Context ctx;
    size_t cur = 0;
    uint8_t btype[4];
    size_t poff = 0, pend = 0;
    while (next_mp4_box(data, bytes.size(), cur, btype, poff, pend)) {
        if (tag_eq(btype, "moov")) {
            parse_mp4_moov(data, poff, pend, ctx);
            break;
        }
    }
    if (ctx.tracks.empty()) return false;
    const Mp4TrackInfo* best = &ctx.tracks[0];
    for (const auto& t : ctx.tracks) {
        const int64_t area = static_cast<int64_t>(std::max(t.stsd_w, t.tkhd_w)) *
                             static_cast<int64_t>(std::max(t.stsd_h, t.tkhd_h));
        const int64_t best_area = static_cast<int64_t>(std::max(best->stsd_w, best->tkhd_w)) *
                                  static_cast<int64_t>(std::max(best->stsd_h, best->tkhd_h));
        if (area > best_area) best = &t;
    }

    out.parsed = true;
    out.container = "mp4";
    out.width = best->stsd_w > 0 ? best->stsd_w : best->tkhd_w;
    out.height = best->stsd_h > 0 ? best->stsd_h : best->tkhd_h;
    if (best->timescale > 0 && best->duration > 0) {
        out.duration_seconds = static_cast<double>(best->duration) / static_cast<double>(best->timescale);
    } else {
        out.duration_seconds = ctx.movie_duration_s;
    }
    if (best->stts_samples > 0 && best->stts_delta > 0 && best->timescale > 0) {
        out.fps = static_cast<double>(best->stts_samples) * static_cast<double>(best->timescale) /
                  static_cast<double>(best->stts_delta);
    }
    return out.width > 0 && out.height > 0;
}

bool read_ebml_id(const uint8_t* data, size_t end, size_t& pos, uint32_t& id_out) {
    if (pos >= end) return false;
    uint8_t first = data[pos];
    if (first == 0) return false;
    int len = 1;
    uint8_t mask = 0x80;
    while (len <= 4 && (first & mask) == 0) {
        mask >>= 1;
        ++len;
    }
    if (len > 4 || pos + static_cast<size_t>(len) > end) return false;
    uint32_t v = 0;
    for (int i = 0; i < len; ++i) {
        v = (v << 8) | data[pos + static_cast<size_t>(i)];
    }
    pos += static_cast<size_t>(len);
    id_out = v;
    return true;
}

bool read_ebml_size(const uint8_t* data, size_t end, size_t& pos, uint64_t& size_out, bool& unknown_out) {
    if (pos >= end) return false;
    uint8_t first = data[pos];
    if (first == 0) return false;
    int len = 1;
    uint8_t mask = 0x80;
    while (len <= 8 && (first & mask) == 0) {
        mask >>= 1;
        ++len;
    }
    if (len > 8 || pos + static_cast<size_t>(len) > end) return false;
    uint64_t v = static_cast<uint64_t>(first & (mask - 1));
    uint64_t all_ones = static_cast<uint64_t>(mask - 1);
    for (int i = 1; i < len; ++i) {
        v = (v << 8) | data[pos + static_cast<size_t>(i)];
        all_ones = (all_ones << 8) | 0xFFu;
    }
    pos += static_cast<size_t>(len);
    unknown_out = (v == all_ones);
    size_out = v;
    return true;
}

uint64_t read_ebml_uint(const uint8_t* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

double read_ebml_float(const uint8_t* p, size_t n) {
    if (n == 4) {
        uint32_t bits = read_be32(p);
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(f));
        return static_cast<double>(f);
    }
    if (n == 8) {
        uint64_t bits = read_be64(p);
        double d = 0.0;
        std::memcpy(&d, &bits, sizeof(d));
        return d;
    }
    return 0.0;
}

bool try_probe_ebml(const std::vector<uint8_t>& bytes, VideoProbeResult& out) {
    if (bytes.size() < 16) return false;
    const uint8_t* data = bytes.data();
    if (data[0] != 0x1A || data[1] != 0x45 || data[2] != 0xDF || data[3] != 0xA3) return false;

    uint64_t ts_scale_ns = 1000000;
    double raw_duration = 0.0;
    int best_w = 0;
    int best_h = 0;
    double best_fps = 0.0;

    size_t pos = 0;
    while (pos < bytes.size()) {
        uint32_t id = 0;
        uint64_t sz = 0;
        bool unknown = false;
        if (!read_ebml_id(data, bytes.size(), pos, id) ||
            !read_ebml_size(data, bytes.size(), pos, sz, unknown)) {
            break;
        }
        size_t elem_end = unknown ? bytes.size() : std::min(bytes.size(), pos + static_cast<size_t>(sz));
        if (id == 0x18538067u) {
            size_t spos = pos;
            while (spos < elem_end) {
                uint32_t sid = 0;
                uint64_t ssz = 0;
                bool sunk = false;
                if (!read_ebml_id(data, elem_end, spos, sid) ||
                    !read_ebml_size(data, elem_end, spos, ssz, sunk)) {
                    break;
                }
                size_t send = sunk ? elem_end : std::min(elem_end, spos + static_cast<size_t>(ssz));
                if (sid == 0x1549A966u) {
                    size_t ipos = spos;
                    while (ipos < send) {
                        uint32_t iid = 0;
                        uint64_t isz = 0;
                        bool iunk = false;
                        if (!read_ebml_id(data, send, ipos, iid) ||
                            !read_ebml_size(data, send, ipos, isz, iunk)) {
                            break;
                        }
                        size_t iend = iunk ? send : std::min(send, ipos + static_cast<size_t>(isz));
                        if (iid == 0x2AD7B1u) ts_scale_ns = read_ebml_uint(data + ipos, iend - ipos);
                        else if (iid == 0x4489u) raw_duration = read_ebml_float(data + ipos, iend - ipos);
                        ipos = iend;
                    }
                } else if (sid == 0x1654AE6Bu) {
                    size_t tpos = spos;
                    while (tpos < send) {
                        uint32_t tid = 0;
                        uint64_t tsz = 0;
                        bool tunk = false;
                        if (!read_ebml_id(data, send, tpos, tid) ||
                            !read_ebml_size(data, send, tpos, tsz, tunk)) {
                            break;
                        }
                        size_t tend = tunk ? send : std::min(send, tpos + static_cast<size_t>(tsz));
                        if (tid == 0xAEu) {
                            uint64_t track_type = 0;
                            uint64_t def_dur_ns = 0;
                            int pw = 0, ph = 0;
                            size_t epos = tpos;
                            while (epos < tend) {
                                uint32_t eid = 0;
                                uint64_t esz = 0;
                                bool eunk = false;
                                if (!read_ebml_id(data, tend, epos, eid) ||
                                    !read_ebml_size(data, tend, epos, esz, eunk)) {
                                    break;
                                }
                                size_t eend = eunk ? tend : std::min(tend, epos + static_cast<size_t>(esz));
                                if (eid == 0x83u) track_type = read_ebml_uint(data + epos, eend - epos);
                                else if (eid == 0x23E383u) def_dur_ns = read_ebml_uint(data + epos, eend - epos);
                                else if (eid == 0xE0u) {
                                    size_t vpos = epos;
                                    while (vpos < eend) {
                                        uint32_t vid = 0;
                                        uint64_t vsz = 0;
                                        bool vunk = false;
                                        if (!read_ebml_id(data, eend, vpos, vid) ||
                                            !read_ebml_size(data, eend, vpos, vsz, vunk)) {
                                            break;
                                        }
                                        size_t vend = vunk ? eend : std::min(eend, vpos + static_cast<size_t>(vsz));
                                        if (vid == 0xB0u) pw = static_cast<int>(read_ebml_uint(data + vpos, vend - vpos));
                                        else if (vid == 0xBAu) ph = static_cast<int>(read_ebml_uint(data + vpos, vend - vpos));
                                        vpos = vend;
                                    }
                                }
                                epos = eend;
                            }
                            if (track_type == 1 && pw > 0 && ph > 0 &&
                                static_cast<int64_t>(pw) * ph > static_cast<int64_t>(best_w) * best_h) {
                                best_w = pw;
                                best_h = ph;
                                best_fps = def_dur_ns > 0 ? 1e9 / static_cast<double>(def_dur_ns) : 0.0;
                            }
                        }
                        tpos = tend;
                    }
                } else if (sid == 0x1F43B675u) {
                    break;
                }
                spos = send;
            }
            break;
        }
        pos = elem_end;
    }

    if (best_w <= 0 || best_h <= 0) return false;
    out.parsed = true;
    out.container = "matroska";
    out.width = best_w;
    out.height = best_h;
    out.fps = best_fps;
    if (raw_duration > 0.0 && ts_scale_ns > 0) {
        out.duration_seconds = raw_duration * static_cast<double>(ts_scale_ns) / 1e9;
    }
    return true;
}

}  // namespace

VideoProbeResult probe_video_container(const std::vector<uint8_t>& bytes) {
    VideoProbeResult res;
    if (try_probe_mp4(bytes, res)) return res;
    if (try_probe_ebml(bytes, res)) return res;
    return res;
}

bool validate_video_policy(const std::vector<uint8_t>& bytes,
                           const VideoPolicy& policy,
                           VideoProbeResult* probe_out,
                           std::string* error) {
    VideoProbeResult probe = probe_video_container(bytes);
    if (probe_out) *probe_out = probe;
    if (!probe.parsed) return true;

    const int max_long = std::max(policy.max_width, policy.max_height);
    const int max_short = std::min(policy.max_width, policy.max_height);
    if (max_long > 0 && max_short > 0 && probe.width > 0 && probe.height > 0) {
        const int vid_long = std::max(probe.width, probe.height);
        const int vid_short = std::min(probe.width, probe.height);
        if (vid_long > max_long || vid_short > max_short) {
            if (error) {
                char buf[256];
                std::snprintf(buf, sizeof(buf),
                              "Video resolution %dx%d exceeds the maximum supported %dx%d (1080p) limit; "
                              "please transcode to 1080p or lower before uploading",
                              probe.width, probe.height, max_long, max_short);
                *error = buf;
            }
            return false;
        }
    }

    if (policy.max_source_fps > 0.0 && probe.fps > policy.max_source_fps + 0.5) {
        if (error) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "Video frame rate %.2f fps exceeds the maximum supported %.0f fps limit; "
                          "please transcode to %.0f fps or lower before uploading",
                          probe.fps, policy.max_source_fps, policy.max_source_fps);
            *error = buf;
        }
        return false;
    }

    if (policy.max_duration_seconds > 0.0 && probe.duration_seconds > policy.max_duration_seconds + 0.5) {
        if (error) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "Video duration %.1fs exceeds the maximum supported %.0fs limit",
                          probe.duration_seconds, policy.max_duration_seconds);
            *error = buf;
        }
        return false;
    }

    return true;
}

}  // namespace qwen4
