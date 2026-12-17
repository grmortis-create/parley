# Third-party parts

| Part | Licence | Note |
|---|---|---|
| FFmpeg, x264, x265 (in `parley-capture.exe`) | GPL v2 or later | The helper is a separate program. Its full source and build scripts are in `native/`. Whoever passes the installer on must also offer this source. |
| DeepFilterNet 3 | MIT or Apache 2.0 | `public/dfn/LICENSE-MIT.txt` |
| GTCRN | MIT | |
| Silero VAD 16 kHz weights (`public/silero/vad.bin`) | MIT, Copyright (c) 2020-present Silero Team | https://github.com/snakers4/silero-vad, run by `public/worklets/vad.js` |
| RNNoise 0.2 | BSD 3-clause, notice below | The code of Parley's own voice filter. Its network was trained further for Parley, starting from the published one, with the project's public speech and noise files and about 1,300 recordings of vaping, breathing, keyboards, mice, desks and rooms from freesound.org, all published under CC0. |
| sonora 0.3 (port of WebRTC's audio processing) | BSD 3-clause | Echo removal, standard noise removal and automatic level |
| RNNoise (older one), Speex DSP | BSD 3-clause | through `@sapphi-red/web-noise-suppressor` (MIT) |
| VB-CABLE | VB-Audio, donationware (https://vb-audio.com/Cable/) | Not included. Downloaded from vb-audio.com only when the user switches on the microphone for other programs and the PC has no virtual cable. |
| NVIDIA Audio Effects SDK | NVIDIA's own licence | Not included. Downloaded from NVIDIA when the user asks for it; the licence is saved next to the files. |
| iroh | MIT or Apache 2.0 | |
| Tauri, React, Lucide, highlight.js, emojibase | MIT / Apache 2.0 / ISC / BSD | |
| Bricolage Grotesque, Commissioner, JetBrains Mono | SIL OFL 1.1 | |

## Notice for RNNoise

    Copyright (c) 2007-2017, 2024 Jean-Marc Valin
    Copyright (c) 2023 Amazon
    Copyright (c) 2017, Mozilla
    Copyright (c) 2005-2017, Xiph.Org Foundation
    Copyright (c) 2003-2004, Mark Borgerding
    
    Redistribution and use in source and binary forms, with or without
    modification, are permitted provided that the following conditions
    are met:
    
    - Redistributions of source code must retain the above copyright
    notice, this list of conditions and the following disclaimer.
    
    - Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in the
    documentation and/or other materials provided with the distribution.
    
    - Neither the name of the Xiph.Org Foundation nor the names of its
    contributors may be used to endorse or promote products derived from
    this software without specific prior written permission.
    
    THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
    ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
    LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
    A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION
    OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
    SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
    LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
    DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
    THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
    (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
    OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
