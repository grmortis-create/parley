"""Small FFmpeg patches Parley needs. Usage: patch-ffmpeg.py <ffmpeg source dir>. Safe to run twice."""
import sys, pathlib
root = pathlib.Path(sys.argv[1]) / "libavfilter"

def patch(name, pairs):
    p = root / name
    s = p.read_text(encoding="utf-8")
    if "PARLEY" in s:
        return
    for a, b in pairs:
        assert s.count(a) == 1, (name, a, s.count(a))
        s = s.replace(a, b)
    p.write_text(s, encoding="utf-8", newline="\n")

# 1. Keep gfxcapture timestamps on the system clock so the app can report real capture latency.
w = root / "vsrc_gfxcapture_winrt.cpp"
s = w.read_text(encoding="utf-8")
if "absolute QPC" not in s:
    a = "    frame->pts -= ctx->first_pts;"
    assert s.count(a) == 1
    w.write_text(s.replace(a, "    /* absolute QPC time */"), encoding="utf-8", newline="\n")

# 2. scale_d3d11: some drivers reject NV12 encoder texture arrays, and the colour space was left to the driver default.
patch("vf_scale_d3d11.c", [
    ("""    ret = av_hwframe_ctx_init(s->hw_frames_ctx_out);
    if (ret < 0) {
        av_buffer_unref(&s->hw_frames_ctx_out);
        return ret;
    }
""", """    ret = av_hwframe_ctx_init(s->hw_frames_ctx_out);
    for (int attempt = 0; ret < 0 && attempt < 2; attempt++) { /* PARLEY: retry with friendlier texture layouts */
        av_buffer_unref(&s->hw_frames_ctx_out);
        s->hw_frames_ctx_out = av_hwframe_ctx_alloc(s->hw_device_ctx);
        if (!s->hw_frames_ctx_out)
            return AVERROR(ENOMEM);
        frames_ctx = (AVHWFramesContext *)s->hw_frames_ctx_out->data;
        frames_ctx->format = AV_PIX_FMT_D3D11;
        frames_ctx->sw_format = s->format;
        frames_ctx->width = s->width;
        frames_ctx->height = s->height;
        frames_ctx->initial_pool_size = attempt ? 0 : 10;
        ((AVD3D11VAFramesContext *)frames_ctx->hwctx)->BindFlags = D3D11_BIND_RENDER_TARGET;
        ret = av_hwframe_ctx_init(s->hw_frames_ctx_out);
    }
    if (ret < 0) {
        av_buffer_unref(&s->hw_frames_ctx_out);
        return ret;
    }
"""),
    ("""    ///< Process the frame
""", """    ///< PARLEY: full-range RGB in, limited-range BT.709 out
    {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs = { 0 }, out_cs = { 0 };
        out_cs.YCbCr_Matrix = 1;
        out_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext->lpVtbl->VideoProcessorSetStreamColorSpace(videoContext, s->processor, 0, &in_cs);
        videoContext->lpVtbl->VideoProcessorSetOutputColorSpace(videoContext, s->processor, &out_cs);
    }

    ///< Process the frame
"""),
])
print("patched")
