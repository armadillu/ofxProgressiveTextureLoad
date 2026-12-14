# ofxProgressiveTextureLoad

[![Build Status](https://travis-ci.org/armadillu/ofxProgressiveTextureLoad.svg?branch=master)](https://travis-ci.org/armadillu/ofxProgressiveTextureLoad)
[![Build status](https://ci.appveyor.com/api/projects/status/2kx6dm9iykkmr7m2/branch/master?svg=true)](https://ci.appveyor.com/project/armadillu/ofxprogressivetextureload/branch/master)

This openFrameworks addon decodes grayscale, RGB and RGBA images on a worker thread.
It can generate mipmaps down to 1×1 and upload them to the GPU over several frames,
starting with the smallest level. The original image keeps its dimensions.

Useful to load very large images... All this while keeping interactive frame rates.

You get notified when the texture is drawable (so that you can start drawing a low res version of it) and you will also get notified when its fully loaded.

also loads textures with no mipmaps.

There's a helper class to help handle a scenario where several simultaneous requests might happen, allowing only N of them to be loaded at the same time.

See the examples for more info.

[demo video](http://youtu.be/aQISt4ruskA) 

The examples use ofxHistoryPlot and ofxTimeMeasurements for profiling.

## Optional JPEG acceleration

By default all images use `ofLoadImage`. To accelerate local JPEGs, add
`ofxTurboJpeg` to your project's `addons.make`, follow that addon's platform
linking instructions and regenerate the project. Define `USE_OFX_TURBOJPEG`
for the whole target or uncomment this line in [ofxProgressiveTextureLoad.h](src/ofxProgressiveTextureLoad.h).

```cpp
#define USE_OFX_TURBOJPEG
```

The definition must reach `ofxProgressiveTextureLoad.cpp`. Defining it only in
`ofApp.cpp` will have no effect. Use the version of `ofxTurboJpeg` with
single-channel decoding and decompression error checks. Each worker uses its own decoder for local
`.jpg`, `.jpeg`, `.jpe` and `.jfif` files, ignoring case. Grayscale JPEGs stay
single-channel and color JPEGs decode to RGB. If TurboJPEG rejects the image,
the worker retries with `ofLoadImage` using the same buffer. Other extensions
and URLs continue through the usual openFrameworks path.

## Mipmap filters

The addon bundles [stb_image_resize2.h v2.51](https://github.com/nothings/stb_image_resize/blob/a4f303e34a92d1410d510cbe85a1781ce4b8c9fd/stb_image_resize2.h).
You can remove ofxOpenCv from your project's addons.make and regenerate the project
if no other code needs it. The loader no longer includes OpenCV headers.

Use the same filter names in standalone and queued loads.

```cpp
loader.setup(&texture, ofxProgressiveTextureLoad::RESIZE_AREA, false);
loader.loadTexture(path, true);
```

| ofxProgressiveTextureLoad constant | Existing integer ID | stb filter |
| --- | --- | --- |
| RESIZE_NEAREST | 0 | Point sampling |
| RESIZE_LINEAR | 1 | Triangle |
| RESIZE_CUBIC (default) | 2 | Catmull-Rom |
| RESIZE_AREA | 3 | Box |
| RESIZE_LANCZOS4 | 4 | Lanczos, two lobes |

Replace old names such as `CV_INTER_AREA` with `ofxProgressiveTextureLoad::RESIZE_AREA`.
The integer arguments still work. Filter kernels and sample positions can differ
from OpenCV, so output pixels may change. RGBA channels are filtered independently.
Each worker resizes one level at a time without starting extra threads.
ARB textures and OpenGL ES targets continue to skip mipmap generation.

## Choosing the first visible mip

Set a target in pixels before starting a load or adding a request to the queue.
The loader chooses the mip whose longer edge is closest to the target, keeping
the higher resolution on a tie. A 128 px target selects 128×128 for a 1024×1024
image and 125×62 for a 4000×2000 photo. Smaller images start at full resolution.

```cpp
loader.setFirstDrawableMipSize(128);
// Or for queued loads
ProgressiveTextureLoadQueue::instance()->setFirstDrawableMipSize(128);
```

Each request captures the pixel target when submitted. The loader uploads
the smallest levels first. When the selected level is
complete, it fires `textureDrawable` and returns from that update. Each
subsequent update exposes at most one sharper level. Draw once after each
update to see the progression. This can add frames to the full load.

Call `setFirstDrawableMipSize(0)` to restore the default, which fires after
three complete levels and continues uploading within the same frame's budget.
The pixel target works with or without the cache and has no effect without mipmaps.

## Optional disk mipmap cache

Caching is off by default. Choose a writable directory and a byte budget before
loading. Relative directories use the OF data path. Use the same budget for
all loaders sharing a directory.

```cpp
const auto directory = ofToDataPath("mipmap-cache", true);
const uint64_t budget = 512ULL * 1024 * 1024; // 512 MiB

loader.setMipmapCache(directory, budget);
loader.setup(&texture, ofxProgressiveTextureLoad::RESIZE_CUBIC, false);
loader.loadTexture(path, true);

// For queued loads, configure the queue before enqueueing.
auto * q = ProgressiveTextureLoadQueue::instance();
q->setMipmapCache(directory, budget);
q->loadTexture(path, &otherTexture, true, false, ofxProgressiveTextureLoad::RESIZE_CUBIC, false);
```

The settings apply to future requests. An empty directory or a zero budget
disables caching and leaves existing files in place. The cache requires desktop
GL and C++17 `std::filesystem`. URLs, non-mipmapped loads and ARB textures
bypass it. In example-Queue, pass `false` for the ARB argument to use mipmaps.

On the first load, a background writer saves raw levels 1 through N in one
`ptl-*.mips` file, about 8 MB for a 4000×2000 RGB image. Level 0 always comes
from the source. On a hit, the worker sends verified levels to the uploader
smallest first. By default, `textureDrawable` fires after three complete levels,
often while the worker is still decoding the original. Wait for `textureReady` to know if
the full load succeeded. A fast preview does not eliminate the full decode.

The key includes the absolute path, file size, modification time, resize filter,
decoder selection and format version. If you replace an image in place, let
its modification time change. Invalid entries are rebuilt from the source.
Background eviction removes least recently used entries when over budget.
Writes are best effort and can finish after `textureReady`. An immediate reload
can still miss. The writer queues up to eight jobs and retains at most 128 MiB
of mipmaps. Images over 32768 pixels on either axis, entries larger than the
budget and writes that exceed these queue limits skip caching.

## Upload budgeting

The queue uses one wall-clock deadline for all active loaders per frame and rotates
which loader gets first access to it. Standalone loaders use their own frame budget.
Allocation and mip-level transitions count toward the deadline. This is a soft limit:
a GL call already in progress can stall past it, and notifications/cleanup still run.

Standalone loaders and the queue target 256 KiB per upload call by default.
Uploads use full-width strips, so narrower images can upload more rows per call.
Each strip contains at least one row, even when that row exceeds the target.

```cpp
q->setTargetTimePerFrame(3.0f); // shared queue budget in milliseconds
q->setBytesPerLoop(256 * 1024); // target bytes per upload call
```

Both setters also exist on standalone loaders. Changing the queue's byte target
updates pending and active loaders too.

## Cancellation and reuse

Call setup, load, update and teardown on the main thread. The loader owns its
worker. Updates upload available levels without waiting for the worker. Destroying
a standalone loader cancels the request and waits for the worker to finish.
An in-progress decode or resize can take time to return.

Keep the destination texture alive through the final `textureReady` event.
After `stopLoadingAsap()`, continue updating until the event arrives. Check
`canceledLoad` before using the texture. A canceled request can have `ok == true`
and may leave a partial upload. The caller decides when to clear the texture.

You can start another request on a standalone loader from its final callback.
The queue owns queued loaders and deletes each one after the callback returns.
Enqueue a new request to load another texture.

## Lifecycle regression test

Build [tests/lifecycle.cpp](tests/lifecycle.cpp) as the sole application source in
a desktop OF target with this addon, using the example's build settings.
Run with an absolute image path and an optional reload count (default 100).
For example, from the addon directory run
`./lifecycle "$PWD/example/bin/data/huge.jpg" 10`.

The test uses a hidden GLFW window and requires a working GL context. Use an
image at least 8 pixels across so that the drawable callback fires. The test
intentionally logs a 1 ms wait timeout and a missing image. It checks worker
cleanup, cancellation before dispatch and during loading, repeated uploads,
and starting new loads from callbacks. Ten reloads exercise all five filters
and check every uploaded mip level's dimensions. The first upload is read back
to check its size and channel count against `ofLoadImage`. To check both JPEG
paths, run with and without `USE_OFX_TURBOJPEG` on `huge.jpg` and
`example-Queue/bin/data/huge_bw.jpg`. A successful run exits with status zero.

## Cache regression test

Build [tests/cache.cpp](tests/cache.cpp) as the sole application source with
`OFX_PTL_CACHE_TEST` defined for the whole desktop target. Run without arguments
for generated odd-sized grayscale, RGB and RGBA fixtures, or pass additional
absolute image paths (at least 8 pixels across) to measure larger images.

```sh
./cache "$PWD/example-Queue/bin/data/huge.jpg" "$PWD/example-Queue/bin/data/huge_bw.jpg" "$PWD/example-Queue/bin/data/huge_a.png"
```

The test uses a hidden GLFW window. It reports cold and warm times to drawable,
completion and the longest update with a 2 ms upload target. It compares all
levels by GL readback and pauses decoding to verify standalone and queued
previews. It also checks the visible level after each update for several
pixel targets. Expect warnings for an ARB request, damaged entries and a deliberately
unwritable cache. The test removes its temporary fixtures after success.

## Notes

On Windows, if using an Nvidia GPU, make sure you go to the Nvidia Driver Settings >> Manage 3D Settings and set "Threaded Optimization" to OFF. Otherwise performance will be greatly reduced.



License
-------
MIT

Compatibility
------------
tested on 0F >=0.8.3

Known issues
------------

Version history
------------
