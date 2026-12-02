#!/usr/bin/env python3
"""patch_lsfg_mvfg.py - the game motion-vector frame generation (2026-11-28, MVFG-DESIGN.md phase 3, HANDOFF item 51).

The motion-vector generator (mvfg.inc) records its own passes in place of LSFG's chain but keeps everything around it:
the frame ring the worker copies the game's frames into, and the output images the present thread shows. It needs
from the backend:
    u64 Advance();                                  // what Record does to the frame count, without LSFG's passes
    VkImageView FrameView(u64 count) const;          // the ring image of frame `count` (sampled)
    VkImageView OutputView(u32 g, u32 target) const; // generation g's output in set `target` (storage)
    void* FrameMappedAt(u64 count) const;            // the ring image of frame `count`: its CPU mapping = GPU address
                                                     // (lsfg_hdr.inc builds its raw 2_10_10_10 descriptors from it)
Switching back to LSFG calls Reset() (its history images are stale by then).
Run on the /tmp work copy after patch_lsfg_multigen.py (setup.sh, G6_MVFG=1). Anchors must match exactly once.
"""
import sys

TAG = "the game MVFG"
S = "/tmp/lsfg-src/"


def patch(name, subs):
    path = S + name
    text = open(path).read()
    if TAG in text:
        print(f"{path}: already patched")
        return
    for old, new in subs:
        n = text.count(old)
        if n != 1:
            sys.exit(f"FAIL {path}: anchor matched {n}x:\n{old[:200]}")
        text = text.replace(old, new)
    open(path, "w").write(text)
    print(f"patched {path} ({len(subs)} edits)")


patch("lsfg_backend.h", [
    ("\tu64 Frames() const { return m_frames; }",
     "\t/* " + TAG + ": the frame count moved on without LSFG's passes (the motion-vector generator records its own) */\n"
     "\tu64 Advance() { m_frames++; return m_count++; }\n"
     "\tu64 Count() const { return m_count; } /* the next frame's count: Record used Count() - 1 (the LSFG Guard) */\n"
     "\tVkImageView FrameView(u64 count) const;\n"
     "\tVkImageView OutputView(u32 g, u32 target = 0) const;\n"
     "\tvoid* FrameMappedAt(u64 count) const;\n"
     "\tu64 Frames() const { return m_frames; }"),
])
patch("lsfg_backend.cpp", [
    ("bool Backend::Record(VkCommandBuffer cmd)\n{",
     "/* " + TAG + " */\n"
     "VkImageView Backend::FrameView(u64 count) const\n"
     "{\n"
     "\treturn m_chain ? m_chain->Input(count).View() : VK_NULL_HANDLE;\n"
     "}\n"
     "\n"
     "VkImageView Backend::OutputView(u32 g, u32 target) const\n"
     "{\n"
     "\tconst LsfgImage* const o = Out(g, target);\n"
     "\treturn o ? o->View() : VK_NULL_HANDLE;\n"
     "}\n"
     "\n"
     "void* Backend::FrameMappedAt(u64 count) const\n"
     "{\n"
     "\treturn m_chain ? m_chain->Input(count).Mapped() : nullptr;\n"
     "}\n"
     "\n"
     "bool Backend::Record(VkCommandBuffer cmd)\n{"),
])
