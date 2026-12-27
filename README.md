# ffmpeg-ffv1
This filter decodes FFV1, the lossless video codec of film and sound archives, with a reduced FFmpeg build carrying this decoder only: grey, YUV of every subsampling and RGB, 8 to 16 bits. The pictures leave in YUV 4:2:0, 8 bits.

## In a page

FFV1 (RFC 9043) is mostly found in Matroska, with FLAC or raw sound beside it, and in AVI:

```html
<video is="universal-video_1" src="master.mkv" using="mm_solver_1.0.18"
       with="webmdmx_1;ffmpeg-ffv1_1;mp4mx_1;libx264_1" controls></video>
```

`avidmx_1` takes the place of `webmdmx_1` for AVI.

## What it gives

The pictures leave on 8 bits in 4:2:0, the only format that the video encoders take. Deeper
samples are rounded and colours averaged, within a field when the picture is interlaced;
red, green and blue become Y'CbCr of BT.709; grey is brought to the range of video;
transparency is left out.

## Checks

21 formats of pixels, 8, 10, 12 and 16 bits, in AVI and in Matroska, against ffmpeg with the
same reduction: the same bytes for YUV 4:2:0, 4:2:2 and 4:4:0 and for grey on 8 bits, at most
1 of difference (2 for RGB) where a deeper sample is rounded. 4:4:4 differs in its colours by
the filter that averages them, and 4:1:1 and 4:1:0 by the way they are spread.

## The library

`lib/` holds libavcodec and libavutil of FFmpeg, configured with
`--disable-everything --enable-decoder=ffv1`, without libswscale. `build_thirdparties.sh`, in
the third-party libraries of the player, gives the whole command.

## Requirements

[CMake](https://cmake.org/) is used as a build system. To install it, follow
[Debian build instructions](developing_in_debian.md).

[Emscripten SDK](https://emscripten.org/) is required for building
WebAssembly artifacts. To install it, follow the
[Download and Install](https://emscripten.org/docs/getting_started/downloads.html)
guide:

```bash
cd $OPT

# Get the emsdk repo.
git clone https://github.com/emscripten-core/emsdk.git

# Enter that directory.
cd emsdk

# Download and install the latest SDK tools.
./emsdk install latest

# Make the "latest" SDK "active" for the current user. (writes ~/.emscripten file)
./emsdk activate latest
```

## Building the accessor

```bash
# Setup EMSDK and other environment variables. In practice EMSDK is set to be
# $OPT/emsdk.
source $OPT/emsdk/emsdk_env.sh

# Assuming you are in the root level of the cloned repo :
emcmake cmake .
emmake make
```

Once built, you can use and distribute ffmpeg-ffv1_1.wasm with your universal tags.

## Rebuilding the ffmpeg libraries

```bash
emconfigure $FFMPEG_SRC/configure --target-os=none --arch=x86_32 \
    --enable-cross-compile --disable-x86asm --disable-inline-asm \
    --disable-stripping --disable-programs --disable-doc \
    --disable-runtime-cpudetect --disable-autodetect --disable-pthreads \
    --pkg-config-flags="--static" --nm="$EMSDK/upstream/bin/llvm-nm" \
    --ar=emar --ranlib=emranlib --cc=emcc --cxx=em++ --objcc=emcc --dep-cc=emcc \
    --enable-pic --disable-everything --enable-decoder=ffv1
emmake make
```

`--disable-everything` is what keeps the accessor at 774 Ko; the same source
built with ffmpeg's defaults produces a 14,8 Mo one.

## Note

FFV1 is the one video codec whose reference implementation *is* ffmpeg: it was
designed inside it and there is no second decoder to build against. GPAC has
had `GF_CODECID_FFV1` all along, but `ff_common.c` upstream has no entry for
it, so nothing could route an FFV1 pid to `ffdec`; the mapping is added here,
and `avidmx` names the `FFV1` compressor fourcc.

## Documentation

For more details, please visit our documentation at https://bevara.com/documentation/develop/.
