cmake_minimum_required(VERSION 3.24)
project(sashfold LANGUAGES CXX VERSION 0.3.1)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Warnings are errors from commit one. A warning left to fester is a defect
# that has simply not been triggered yet.
add_library(sashfold_warnings INTERFACE)
if(MSVC)
  target_compile_options(sashfold_warnings INTERFACE /W4 /WX /permissive-)
else()
  target_compile_options(sashfold_warnings INTERFACE
    -Wall -Wextra -Wpedantic -Werror -ffp-contract=off
    -Wshadow -Wnon-virtual-dtor -Wold-style-cast -Wdouble-promotion)
endif()

# The first thread's stack: a page's recursion is measured against the
# stack it runs on (platform::js_stack_budget_for), and V8 lets a page
# twelve thousand calls deep; at the engine's ~2.8 KB a call that is more
# than the 8 MB a Linux process starts with, so Linux raises its own limit
# at start (platform::widen_main_thread_stack) and the two whose first
# thread is sized at link time are given the same 256 MB here — a reserve,
# never touched past what a script uses. On Windows the figure is also the
# reserve every later thread gets (platform/ScriptThread.h).
if(MINGW)
  add_link_options(-Wl,--stack,268435456)
elseif(APPLE)
  add_link_options(-Wl,-stack_size,0x10000000)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # A thread the standard library starts (the compositor, the HTTP/2 and
  # WebSocket readers, video, sound) gets the C library's default stack:
  # eight megabytes on glibc, 128 KB on musl. musl takes the size written in
  # the executable's PT_GNU_STACK header as that default instead, so the
  # same eight megabytes are written there; glibc reads no size from it.
  add_link_options(-Wl,-z,stack-size=8388608)
endif()

# The fuzzing lane (see fuzz/README.md): only on request, and only clang
# carries libFuzzer. Every object in the build gets the coverage hooks and
# both sanitizers, so a harness sees and checks the code it drives rather
# than its own file alone; the programs that are not harnesses link the
# same runtimes without libFuzzer's main.
option(SASHFOLD_FUZZ "Build libFuzzer harnesses (requires clang)" OFF)
option(SASHFOLD_PORTABLE "Link the C++ runtime into the sashfold binary, for a release that runs on older distributions" OFF)
option(SASHFOLD_DEV_BIN "Copy each build of sashfold to bin/sashfold at the top of the source tree, the one dev build to run (on for the developer's own build only: other builds never write into the tree)" OFF)
option(SASHFOLD_VM_COUNTS "Count the script run loop's instructions by opcode, for js_probe --vm-profile (costs every page about 2 per cent)" OFF)
if(SASHFOLD_FUZZ)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "SASHFOLD_FUZZ requires a clang toolchain")
  endif()
  add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all -g -O1)
  add_link_options(-fsanitize=fuzzer-no-link,address,undefined)
endif()

# The curves' constants are worked out at compile time (src/crypto/Ec.cpp);
# P-521's nine limbs take clang past its default constexpr step limit.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set_source_files_properties(src/crypto/Ec.cpp PROPERTIES COMPILE_OPTIONS "-fconstexpr-steps=100000000")
endif()

add_library(sashfold_core STATIC
  src/auth/Attestation.cpp
  src/auth/Cbor.cpp
  src/auth/Client.cpp
  src/auth/ClientData.cpp
  src/auth/ClientPin.cpp
  src/auth/Cose.cpp
  src/auth/CredentialManagement.cpp
  src/auth/Ctap2.cpp
  src/auth/CtapHid.cpp
  src/auth/DerWriter.cpp
  src/auth/HidDescriptor.cpp
  src/auth/KeyManagement.cpp
  src/auth/PinProtocol.cpp
  src/auth/U2f.cpp
  src/bindings/Binary.cpp
  src/bindings/Canvas.cpp
  src/bindings/BlobUrls.cpp
  src/bindings/Cssom.cpp
  src/bindings/CustomElements.cpp
  src/bindings/Document.cpp
  src/bindings/Driver.cpp
  src/bindings/Events.cpp
  src/bindings/Extension.cpp
  src/bindings/Fetch.cpp
  src/bindings/FileSystem.cpp
  src/bindings/FormSubmission.cpp
  src/bindings/Fullscreen.cpp
  src/bindings/Geometry.cpp
  src/bindings/Auxiliary.cpp
  src/bindings/History.cpp
  src/bindings/HtmlElements.cpp
  src/bindings/TopLayer.cpp
  src/bindings/ImportMaps.cpp
  src/bindings/IndexedDb.cpp
  src/bindings/Animations.cpp
  src/bindings/Intersection.cpp
  src/bindings/LayoutOracle.cpp
  src/bindings/Media.cpp
  src/bindings/MediaStream.cpp
  src/bindings/PermissionsPolicy.cpp
  src/bindings/WebAudio.cpp
  src/bindings/Eme.cpp
  src/bindings/Mutations.cpp
  src/bindings/Navigator.cpp
  src/bindings/Node.cpp
  src/bindings/Scrolling.cpp
  src/bindings/TypedOm.cpp
  src/bindings/Origin.cpp
  src/bindings/WebCrypto.cpp
  src/bindings/WebAuthn.cpp
  src/bindings/FileReader.cpp
  src/bindings/SvgElements.cpp
  src/bindings/WebSockets.cpp
  src/bindings/BroadcastChannel.cpp
  src/bindings/ExtensionPosts.cpp
  src/bindings/Clipboard.cpp
  src/bindings/WebApis.cpp
  src/bindings/WebLocks.cpp
  src/bindings/Notifications.cpp
  src/bindings/FontFace.cpp
  src/bindings/ElementInternals.cpp
  src/bindings/Attributes.cpp
  src/bindings/Collections.cpp
  src/bindings/ResizeObserver.cpp
  src/bindings/Performance.cpp
  src/bindings/InnerText.cpp
  src/bindings/Range.cpp
  src/bindings/Selection.cpp
  src/bindings/Editing.cpp
  src/bindings/DragDrop.cpp
  src/bindings/Reflect.cpp
  src/bindings/ShadowDom.cpp
  src/bindings/Traversal.cpp
  src/bindings/TrustedTypes.cpp
  src/bindings/Activation.cpp
  src/bindings/Realm.cpp
  src/bindings/Refresh.cpp
  src/bindings/Streams.cpp
  src/bindings/SpecifiedValue.cpp
  src/bindings/Shorthands.cpp
  src/bindings/Style.cpp
  src/bindings/StructuredClone.cpp
  src/bindings/Tasks.cpp
  src/bindings/Storage.cpp
  src/bindings/Window.cpp
  src/bindings/WindowProxy.cpp
  src/bindings/Workers.cpp
  src/bindings/Opener.cpp
  src/bindings/Ports.cpp
  src/bindings/StringList.cpp
  src/bindings/Xhr.cpp
  src/bindings/generated/HtmlElements.gen.cpp
  src/core/Base64.cpp
  src/core/Bidi.cpp
  src/core/AnimatedImage.cpp
  src/core/Bitmap.cpp
  src/core/Reaper.cpp
  src/core/LineBreak.cpp
  src/core/WordBreak.cpp
  src/core/Bmp.cpp
  src/core/Gif.cpp
  src/core/Brotli.cpp
  src/core/Inflate.cpp
  src/core/EmbeddedColor.cpp
  src/core/Exif.cpp
  src/core/Jpeg.cpp
  src/core/Webp.cpp
  src/core/Json.cpp
  src/core/Normalize.cpp
  src/core/Png.cpp
  src/core/RoundRect.cpp
  src/core/Timeline.cpp
  src/core/TextEncoding.cpp
  src/core/EncodingData.cpp
  src/core/Unicode.cpp
  src/core/Zip.cpp
  src/crypto/Aes.cpp
  src/crypto/AesGcm.cpp
  src/crypto/AesModes.cpp
  src/crypto/BigInt.cpp
  src/crypto/ChaCha20Poly1305.cpp
  src/crypto/Ec.cpp
  src/crypto/Ed25519.cpp
  src/crypto/Rsa.cpp
  src/crypto/Md5.cpp
  src/crypto/Sha1.cpp
  src/crypto/Sha2.cpp
  src/crypto/Sha3.cpp
  src/crypto/MlKem.cpp
  src/crypto/X25519.cpp
  src/css/AnchorStyle.cpp
  src/css/Animation.cpp
  src/css/Alignment.cpp
  src/css/ColorInput.cpp
  src/css/ColorSpaces.cpp
  src/css/ContainerQueries.cpp
  src/css/CounterStyles.cpp
  src/css/Easing.cpp
  src/css/FontFeatures.cpp
  src/css/Grid.cpp
  src/css/Interpolation.cpp
  src/css/LengthMath.cpp
  src/css/Transform.cpp
  src/css/Parser.cpp
  src/css/PropertyAliases.cpp
  src/css/RegisteredProperties.cpp
  src/css/OverflowStyle.cpp
  src/css/TextDecorStyle.cpp
  src/css/ScrollStyle.cpp
  src/css/ShapeOutside.cpp
  src/css/Selector.cpp
  src/css/StyleDifference.cpp
  src/css/StyleResolver.cpp
  src/css/Stylesheets.cpp
  src/css/Tokenizer.cpp
  src/dom/Dom.cpp
  src/dom/Direction.cpp
  src/dom/Focus.cpp
  src/dom/Forms.cpp
  src/a11y/Roles.cpp
  src/a11y/Semantics.cpp
  src/a11y/PageSources.cpp
  src/a11y/Automation.cpp
  src/a11y/Tree.cpp
  src/a11y/Asked.cpp
  src/a11y/Copy.cpp
  src/bindings/Aria.cpp
  src/layout/Columns.cpp
  src/layout/FloatOutline.cpp
  src/layout/ScrollSnap.cpp
  src/layout/Controls.cpp
  src/layout/DateField.cpp
  src/layout/GridAlgorithm.cpp
  src/layout/Layout.cpp
  src/layout/MediaControls.cpp
  src/layout/RunGlyphs.cpp
  src/layout/SelectionStyle.cpp
  src/layout/TableBorders.cpp
  src/layout/TableStructure.cpp
  src/layout/TableWidths.cpp
  src/media/Celt.cpp
  src/media/Opus.cpp
  src/media/Vorbis.cpp
  src/media/webaudio/Graph.cpp
  src/media/webaudio/Nodes.cpp
  src/media/RangeDecoder.cpp
  src/media/StreamBuffer.cpp
  src/media/VideoPipeline.cpp
  src/media/Vp8.cpp
  src/media/Vp8Data.cpp
  src/media/Vp9.cpp
  src/media/Vp9Data.cpp
  src/media/Vp9Software.cpp
  src/media/Vp9SoftwareLoopFilter.cpp
  src/media/Vp9SoftwareRecon.cpp
  src/media/Vp9SoftwareTile.cpp
  src/media/Vp9Transforms.cpp
  src/media/Wav.cpp
  src/media/WebM.cpp
  src/media/DecodeAudio.cpp
  src/media/Flac.cpp
  src/media/Mdct.cpp
  src/media/Mp3.cpp
  src/media/Mp4.cpp
  src/media/Ogg.cpp
  src/media/Cenc.cpp
  src/media/ClearKey.cpp
  src/media/H264.cpp
  src/media/H264Data.cpp
  src/media/H264Decoder.cpp
  src/media/H264Software.cpp
  src/media/H264SoftwareDeblock.cpp
  src/media/H264SoftwareParse.cpp
  src/media/H264SoftwarePredict.cpp
  src/media/H264SoftwareResidual.cpp
  src/media/FrameDecoders.cpp
  src/media/Aac.cpp
  src/media/AudioDecoders.cpp
  src/media/Resampler.cpp
  src/media/AacData.cpp
  src/media/Mp3Data.cpp
  src/media/VorbisData.cpp
  src/media/Yuv.cpp
  src/net/Cache.cpp
  src/net/Connections.cpp
  src/net/Proxy.cpp
  src/net/RequestOwner.cpp
  src/net/Cookies.cpp
  src/net/Hsts.cpp
  src/net/Csp.cpp
  src/net/DataUrl.cpp
  src/net/FetchPool.cpp
  src/net/Filters.cpp
  src/net/PublicSuffix.cpp
  src/net/PublicSuffixData.cpp
  src/net/Hpack.cpp
  src/net/Http.cpp
  src/net/HttpAuth.cpp
  src/net/Http2.cpp
  src/net/Http2Session.cpp
  src/net/Idna.cpp
  src/net/Url.cpp
  src/net/WebSocket.cpp
  src/net/WebSocketFrames.cpp
  src/net/tls/Der.cpp
  src/net/tls/Tls13.cpp
  src/net/tls/TrustStore.cpp
  src/net/tls/Validate.cpp
  src/net/tls/X509.cpp
  src/paint/Blur.cpp
  src/paint/Canvas2D.cpp
  src/paint/DisplayList.cpp
  src/paint/Effects.cpp
  src/paint/FilterGraph.cpp
  src/paint/Icc.cpp
  src/paint/PictureColor.cpp
  src/paint/Painter.cpp
  src/platform/Clipboard.cpp
  src/platform/AudioVirtual.cpp
  src/platform/CaptureVirtual.cpp
  src/ui/CaptureHub.cpp
  src/media/Constraints.cpp
  src/media/VoiceMicrophone.cpp
  src/media/VoiceProcessing.cpp
  src/platform/PulseProtocol.cpp
  src/platform/MemoryWatch.cpp
  src/platform/Notifier.cpp
  src/platform/Accessibility.cpp
  src/platform/FileChooser.cpp
  src/platform/HostCache.cpp
  src/platform/Tls.cpp
  src/platform/Touch.cpp
  src/platform/UserFolders.cpp src/platform/ReadFile.cpp
  src/platform/Window.cpp
  src/storage/FileSystem.cpp
  src/storage/IndexedDb.cpp
  src/storage/IndexedDbSession.cpp
  src/pdf/CMap.cpp
  src/pdf/ColorSpace.cpp
  src/pdf/Document.cpp
  src/pdf/Encoding.cpp
  src/pdf/Extract.cpp
  src/pdf/EncodingData.cpp
  src/pdf/Filters.cpp
  src/pdf/Font.cpp
  src/pdf/FontEmbed.cpp
  src/pdf/Form.cpp
  src/pdf/FormScript.cpp
  src/pdf/FormScriptPrelude.cpp
  src/pdf/Writer.cpp
  src/media/Ps.cpp
  src/media/Sbr.cpp
  src/media/SbrData.cpp
  src/pdf/Function.cpp
  src/pdf/Image.cpp
  src/pdf/Ccitt.cpp
  src/pdf/Std14Metrics.cpp
  src/pdf/Jbig2.cpp
  src/pdf/Jpx.cpp
  src/pdf/JpxTier1.cpp
  src/pdf/Mq.cpp
  src/pdf/Object.cpp
  src/pdf/Parser.cpp
  src/pdf/Render.cpp
  src/pdf/Security.cpp
  src/pdf/Shading.cpp
  src/pdf/Text.cpp
  src/pdf/Type1.cpp
  src/svg/Raster.cpp
  src/svg/Smil.cpp
  src/svg/Svg.cpp
  src/xml/Parser.cpp
  src/text/Cff.cpp
  src/text/CharacterProperties.cpp
  src/text/Spell.cpp
  src/text/Face.cpp
  src/text/FontManager.cpp
  src/text/OpenTypeLayout.cpp
  src/text/Rasterizer.cpp
  src/text/SashfoldMono.cpp
  src/text/ShapedText.cpp
  src/text/Shaper.cpp
  src/text/ShaperArabic.cpp
  src/text/ShaperFallback.cpp
  src/text/ShaperHangul.cpp
  src/text/ShaperHebrew.cpp
  src/text/ShaperIndic.cpp
  src/text/ShaperKhmer.cpp
  src/text/ShaperMyanmar.cpp
  src/text/ShaperSyllabic.cpp
  src/text/ShaperThai.cpp
  src/text/ShaperUse.cpp
  src/text/TrueType.cpp
  src/text/TrueTypeWriter.cpp
  src/text/Woff.cpp
  src/ui/Bookmarks.cpp
  src/ui/BookmarkSources.cpp
  src/ui/BookmarksPage.cpp
  src/ui/Browser.cpp
  src/ui/BrowserAddress.cpp
  src/ui/BrowserOmnibox.cpp
  src/ui/BrowserBookmarks.cpp
  src/ui/BrowserClipboard.cpp
  src/ui/BrowserControls.cpp
  src/ui/BrowserDevtools.cpp
  src/ui/BrowserDownloads.cpp
  src/ui/BrowserDrag.cpp
  src/ui/BrowserEngines.cpp
  src/ui/BrowserExtensionPages.cpp
  src/ui/BrowserExtensions.cpp
  src/ui/BrowserFind.cpp
  src/ui/BrowserInput.cpp
  src/ui/BrowserLinks.cpp src/ui/BrowserFrames.cpp
  src/ui/BrowserLoading.cpp
  src/ui/BrowserMedia.cpp
  src/ui/BrowserMenus.cpp
  src/ui/BrowserMotion.cpp
  src/ui/BrowserNewTab.cpp
  src/ui/BrowserPaint.cpp
  src/ui/BrowserPointer.cpp
  src/ui/BrowserPrompts.cpp
  src/ui/BrowserRealm.cpp
  src/ui/BrowserSelection.cpp
  src/ui/BrowserSession.cpp
  src/ui/BrowserSettings.cpp
  src/ui/BrowserTabs.cpp
  src/ui/BrowserView.cpp
  src/ui/BrowserWords.cpp
  src/ui/BuiltinChooser.cpp
  src/ui/ControlPickers.cpp
  src/ui/ChromeAccessibility.cpp
  src/ui/FieldEdit.cpp
  src/ui/SpellService.cpp
  src/ui/Cosmetic.cpp
  src/ui/BrowserNews.cpp
  src/ui/BrowserDoor.cpp
  src/ui/BrowserAway.cpp
  src/ui/BrowserServes.cpp
  src/ui/CaptureDoor.cpp
  src/ui/DatabasesDoor.cpp
  src/ui/FilesDoor.cpp src/ui/ChosenFiles.cpp
  src/ui/PageAsks.cpp
  src/ui/LoaderDoor.cpp
  src/ui/PageBeginning.cpp
  src/ui/PageDrawn.cpp
  src/ui/PageNews.cpp
  src/ui/PageSaid.cpp
  src/ui/PicturePool.cpp
  src/ui/DownloadBar.cpp
  src/ui/DownloadBarLook.cpp
  src/ui/DownloadBarsPage.cpp
  src/ui/DownloadList.cpp
  src/ui/DownloadManager.cpp
  src/ui/Downloads.cpp
  src/ui/AddonsPage.cpp
  src/ui/DownloadsPage.cpp
  src/ui/DownloadsPanel.cpp
  src/ui/Forms.cpp
  src/ui/History.cpp
  src/ui/HistoryPage.cpp
  src/ui/ProxyScript.cpp
  src/ui/Search.cpp
  src/ui/Settings.cpp
  src/ui/SiteRules.cpp
  src/ui/SitePage.cpp
  src/ui/SettingsPage.cpp
  src/ui/WorldClocks.cpp
  src/ui/Icons.cpp
  src/ui/InternalPages.cpp
  src/ui/NewTabPage.cpp
  src/ui/NewTabStore.cpp
  src/ui/Weather.cpp
  src/ui/KeySettings.cpp
  src/ui/KeySheet.cpp
  src/ui/PageDialogs.cpp
  src/ui/ChromeText.cpp
  src/ui/DialogSheet.cpp
  src/ui/FieldMessage.cpp
  src/ui/SecurityKeys.cpp
  src/ui/Frames.cpp
  src/ui/PageAccessibility.cpp
  src/ui/PageCompositor.cpp
  src/ext/Api.cpp
  src/ext/Bus.cpp
  src/ext/Manifest.cpp
  src/ext/MatchPattern.cpp
  src/ext/Messages.cpp
  src/ext/Mirror.cpp
  src/ext/NetRules.cpp
  src/ext/Package.cpp
  src/ext/Permissions.cpp
  src/ext/Menus.cpp
  src/ext/Names.cpp
  src/ext/Idle.cpp
  src/platform/Presence.cpp
  src/ext/NativeHosts.cpp
  src/ext/Omnibox.cpp
  src/ext/Requests.cpp
  src/ext/Scripts.cpp
  src/ext/Resources.cpp
  src/ext/Storage.cpp
  src/ext/Stores.cpp
  src/ext/XpiSignature.cpp
  src/ext/Store.cpp
  src/gpu/FramePlan.cpp
  src/gpu/MadePictures.cpp
  src/gpu/YuvPicture.cpp
  src/gpu/Spirv.cpp
  src/gpu/glsl/Builtins.cpp
  src/gpu/glsl/Checker.cpp
  src/gpu/glsl/Compiler.cpp
  src/gpu/glsl/Expressions.cpp
  src/gpu/glsl/Generator.cpp
  src/gpu/glsl/GeneratorExpressions.cpp
  src/gpu/glsl/Layout.cpp
  src/gpu/glsl/Linker.cpp
  src/gpu/glsl/Parser.cpp
  src/gpu/glsl/Preprocessor.cpp
  src/gpu/glsl/Tree.cpp
  src/gpu/Shaders.cpp
  src/gpu/raster/DrawnPicture.cpp
  src/gpu/raster/Shaders.cpp
  src/ui/PageImages.cpp
  src/ui/PdfViewer.cpp
  src/ui/PdfViewerPage.cpp
  src/ui/PictureDecodes.cpp
  src/ui/Reader.cpp
  src/ui/Script.cpp
  src/ui/ShellLoader.cpp
  src/ui/SourceSet.cpp
  src/ui/Theme.cpp
  src/ui/ThemeGallery.cpp
  src/ui/ThemeImport.cpp
  src/ui/UpdateCheck.cpp
  src/ui/UpdatePackage.cpp
  src/wasm/Decoder.cpp
  src/wasm/Instantiate.cpp
  src/wasm/Jit.cpp
  src/wasm/JitA64.cpp
  src/wasm/Machine.cpp
  src/wasm/Simd.cpp
  src/wasm/Types.cpp
  src/wasm/Validator.cpp
  src/html/DocumentBase.cpp
  src/html/Encoding.cpp
  src/html/EncodingGuess.cpp
  src/html/InputStream.cpp
  src/html/PreloadScanner.cpp
  src/html/Serializer.cpp
  src/html/Tokenizer.cpp
  src/html/TreeBuilder.cpp
  src/html/TreeDump.cpp
  src/js/BigInteger.cpp
  src/js/Compiler.cpp
  src/js/Conversions.cpp
  src/js/Heap.cpp
  src/js/Interpreter.cpp
  src/js/Lexer.cpp
  src/js/MissCensus.cpp
  src/js/Module.cpp
  src/js/Objects.cpp
  src/js/Shape.cpp
  src/js/Feedback.cpp
  src/js/Parser.cpp
  src/js/Regex.cpp
  src/js/ScriptPreparer.cpp
  src/js/RuntimeArray.cpp
  src/js/RuntimeArrayBuffer.cpp
  src/js/RuntimeBigInt.cpp
  src/js/RuntimeCollections.cpp
  src/js/RuntimeDate.cpp
  src/js/RuntimeDisposable.cpp
  src/js/RuntimeIteratorHelpers.cpp
  src/js/RuntimeGenerator.cpp
  src/js/RuntimeIntl.cpp
  src/js/RuntimeIntlDate.cpp
  src/js/RuntimeIntlDuration.cpp
  src/js/RuntimeIntlNumber.cpp
  src/js/RuntimeIntlText.cpp
  src/js/RuntimeIterator.cpp
  src/js/RuntimeJson.cpp
  src/js/RuntimeNumber.cpp
  src/js/RuntimeObject.cpp
  src/js/RuntimePromise.cpp
  src/js/RuntimeProxy.cpp
  src/js/RuntimeString.cpp
  src/js/RuntimeTypedArray.cpp
  src/js/RuntimeShared.cpp
  src/js/RuntimeWasm.cpp
  src/js/Strings.cpp
  src/js/TimeZone.cpp
  src/js/TimeZoneData.cpp
  src/js/Vm.cpp
  src/js/Waiters.cpp
  src/js/jit/AssemblerA64.cpp
  src/js/jit/AssemblerX64.cpp
  src/js/jit/Baseline.cpp
  src/js/jit/Graph.cpp
  src/js/jit/GraphCode.cpp
  src/js/jit/BaselineA64.cpp
)
# Where Vulkan is spoken: the window's compositor, pages drawn on the GPU, WebGL.
if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(sashfold_core PUBLIC SASHFOLD_VULKAN=1)
  target_sources(sashfold_core PRIVATE src/gpu/vulkan/Library.cpp src/gpu/vulkan/Device.cpp src/gpu/vulkan/Compositor.cpp
    src/gpu/vulkan/Swapchain.cpp src/gpu/vulkan/TakenPicture.cpp src/gpu/raster/Rasterizer.cpp src/gpu/raster/VulkanPagePainter.cpp)
endif()
if(WIN32)
  target_sources(sashfold_core PRIVATE src/platform/win32/ClipboardWin32.cpp src/platform/win32/RandomWin32.cpp src/platform/win32/NetWin32.cpp src/platform/win32/TlsWin32.cpp src/platform/win32/MemoryWin32.cpp src/platform/win32/HeldFileWin32.cpp src/platform/win32/ExecutableMemoryWin32.cpp
    src/platform/win32/WindowWin32.cpp src/platform/win32/FontsWin32.cpp src/platform/AudioNone.cpp src/platform/CaptureNone.cpp src/media/Vp9AcceleratorNone.cpp src/media/H264AcceleratorNone.cpp
    src/platform/ProgramStarterNone.cpp src/platform/win32/ConfineWin32.cpp src/platform/win32/NotifierWin32.cpp src/platform/win32/CaretBlinkWin32.cpp src/platform/win32/AppearanceWin32.cpp src/platform/win32/PresenceWin32.cpp
    src/platform/win32/FileChooserWin32.cpp src/platform/win32/PrintWin32.cpp src/platform/FidoHidNone.cpp src/platform/SharedMemoryNone.cpp
    src/platform/win32/OpenWin32.cpp src/platform/win32/UserFoldersWin32.cpp src/platform/win32/ProcessWin32.cpp src/platform/win32/MappedFileWin32.cpp
    src/platform/AccessibilityNone.cpp)
  target_link_libraries(sashfold_core PUBLIC ws2_32 secur32 user32 gdi32 bcrypt ole32 shell32 uuid advapi32 imm32 comdlg32 crypt32)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The Wayland window speaks the wire protocol over the compositor's socket
  # itself, so the import table stays libc and the language runtime.
  target_sources(sashfold_core PRIVATE src/platform/posix/RandomPosix.cpp src/platform/posix/NetPosix.cpp src/platform/posix/TlsPosix.cpp src/platform/posix/MemoryPosix.cpp src/platform/posix/HeldFilePosix.cpp src/platform/posix/ExecutableMemoryPosix.cpp
    src/platform/posix/FontsPosix.cpp src/platform/linux/Wayland.cpp src/platform/linux/Xkb.cpp
    src/platform/linux/WindowWayland.cpp src/platform/linux/ClipboardWayland.cpp src/platform/linux/AudioPulse.cpp src/platform/linux/PulseConnection.cpp
    src/platform/linux/CapturePulse.cpp src/platform/linux/CaptureV4l2.cpp src/platform/linux/CaptureWatchLinux.cpp
    src/media/linux/Vp9Accelerators.cpp src/media/linux/VulkanVideo.cpp src/media/linux/Vp9Vulkan.cpp src/media/linux/Vp9Vaapi.cpp
    src/media/linux/H264Accelerators.cpp src/media/linux/H264Vulkan.cpp src/media/linux/H264Vaapi.cpp
    src/platform/linux/ProgramStarterLinux.cpp src/platform/linux/PageProcessLinux.cpp src/ui/PageLine.cpp src/platform/linux/Doorkeeper.cpp src/platform/linux/SharedMemoryLinux.cpp src/platform/linux/SecretPlaces.cpp src/platform/linux/ConfineLinux.cpp src/platform/linux/DBus.cpp src/platform/linux/NotifierDBus.cpp src/platform/linux/CaretBlinkLinux.cpp src/platform/linux/AppearanceLinux.cpp src/platform/linux/PresenceLinux.cpp
    src/platform/linux/FileChooserPortal.cpp src/platform/linux/PrintPortal.cpp src/platform/linux/FidoHidLinux.cpp
    src/platform/linux/OpenPortal.cpp src/platform/posix/UserFoldersPosix.cpp src/platform/posix/ProcessPosix.cpp src/platform/posix/MappedFilePosix.cpp
    src/platform/linux/AccessibilityAtspi.cpp src/platform/linux/AtspiMap.cpp src/platform/linux/AtspiText.cpp)
else()
  target_sources(sashfold_core PRIVATE src/platform/posix/ClipboardPosix.cpp src/platform/posix/RandomPosix.cpp src/platform/posix/NetPosix.cpp src/platform/posix/TlsPosix.cpp src/platform/posix/MemoryPosix.cpp src/platform/posix/HeldFilePosix.cpp src/platform/posix/ExecutableMemoryPosix.cpp
    src/platform/posix/WindowPosix.cpp src/platform/posix/FontsPosix.cpp src/platform/AudioNone.cpp src/platform/CaptureNone.cpp src/media/Vp9AcceleratorNone.cpp src/media/H264AcceleratorNone.cpp
    src/platform/ProgramStarterNone.cpp src/platform/ConfineNone.cpp src/platform/NotifierNone.cpp src/platform/CaretBlinkDefault.cpp src/platform/AppearanceDefault.cpp src/platform/PresenceNone.cpp
    src/platform/FileChooserNone.cpp src/platform/PrintNone.cpp src/platform/FidoHidNone.cpp src/platform/SharedMemoryNone.cpp
    src/platform/OpenFileNone.cpp src/platform/posix/UserFoldersPosix.cpp src/platform/posix/ProcessPosix.cpp src/platform/posix/MappedFilePosix.cpp
    src/platform/AccessibilityNone.cpp)
endif()
if(NOT WIN32)
  # The memory watch's thread (platform/MemoryWatch): the one thread the
  # engine has beside its own. On Windows it is kernel32's CreateThread.
  find_package(Threads REQUIRED)
  target_link_libraries(sashfold_core PUBLIC Threads::Threads)
endif()
target_include_directories(sashfold_core PUBLIC src)
# The engine's own code written in JS (src/bindings/*.js), compiled in as
# strings: read again whenever one of them changes.
function(sashfold_embed_js name variable)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/bindings/${name}.js)
  file(READ ${CMAKE_SOURCE_DIR}/src/bindings/${name}.js SASHFOLD_JS)
  # In pieces cut at line ends, each well under the 65,536 characters a
  # compiler must take in one literal (clang's -Woverlength-strings counts
  # adjacent literals as one, so the pieces are an array).
  set(SASHFOLD_JS_PARTS "")
  string(LENGTH "${SASHFOLD_JS}" SASHFOLD_JS_LEFT)
  while(SASHFOLD_JS_LEFT GREATER 0)
    string(SUBSTRING "${SASHFOLD_JS}" 0 16000 SASHFOLD_JS_PIECE)
    string(LENGTH "${SASHFOLD_JS_PIECE}" SASHFOLD_JS_TAKEN)
    if(SASHFOLD_JS_TAKEN LESS SASHFOLD_JS_LEFT)
      string(FIND "${SASHFOLD_JS_PIECE}" "\n" SASHFOLD_JS_CUT REVERSE)
      if(SASHFOLD_JS_CUT GREATER_EQUAL 0)
        math(EXPR SASHFOLD_JS_TAKEN "${SASHFOLD_JS_CUT} + 1")
        string(SUBSTRING "${SASHFOLD_JS}" 0 ${SASHFOLD_JS_TAKEN} SASHFOLD_JS_PIECE)
      endif()
    endif()
    string(APPEND SASHFOLD_JS_PARTS "    R\"SFJS(${SASHFOLD_JS_PIECE})SFJS\",\n")
    string(SUBSTRING "${SASHFOLD_JS}" ${SASHFOLD_JS_TAKEN} -1 SASHFOLD_JS)
    math(EXPR SASHFOLD_JS_LEFT "${SASHFOLD_JS_LEFT} - ${SASHFOLD_JS_TAKEN}")
  endwhile()
  set(SASHFOLD_JS_NAME ${name})
  set(SASHFOLD_JS_VARIABLE ${variable})
  file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/generated/bindings/${name}Source.h
    CONTENT "// Generated from src/bindings/@SASHFOLD_JS_NAME@.js; do not edit.\n#pragma once\n#include <string_view>\nnamespace sashfold::bindings {\ninline constexpr std::string_view @SASHFOLD_JS_VARIABLE@[] = {\n@SASHFOLD_JS_PARTS@};\n}\n"
    @ONLY)
endfunction()
sashfold_embed_js(Streams streams_source_parts)
sashfold_embed_js(WebApis web_apis_source_parts)
sashfold_embed_js(Extension extension_source_parts)
target_include_directories(sashfold_core PRIVATE ${CMAKE_BINARY_DIR}/generated)
# The one place the version lives: the user-agent string and the about page read it from here.
target_compile_definitions(sashfold_core PUBLIC SASHFOLD_VERSION="${PROJECT_VERSION}")
if(SASHFOLD_VM_COUNTS)
  target_compile_definitions(sashfold_core PUBLIC SASHFOLD_VM_COUNTS)
endif()
target_link_libraries(sashfold_core PRIVATE sashfold_warnings)

# WebGL: the GL state a page's context is (drawn through Vulkan, on a
# device of its own that is opened when a page first asks for a context),
# and the interfaces a script sees.
target_sources(sashfold_core PRIVATE
  src/bindings/WebGL.cpp
  src/bindings/WebGL2Calls.cpp
  src/bindings/WebGLCalls.cpp
  src/bindings/WebGLExtensions.cpp
  src/gpu/gl/Buffers.cpp
  src/gpu/gl/Context.cpp
  src/gpu/gl/Draw.cpp
  src/gpu/gl/Formats.cpp
  src/gpu/gl/Framebuffers.cpp
  src/gpu/gl/Gpu.cpp
  src/gpu/gl/Programs.cpp
  src/gpu/gl/Queries.cpp
  src/gpu/gl/State.cpp
  src/gpu/gl/Textures.cpp)

add_executable(sashfold src/main.cpp)
target_link_libraries(sashfold PRIVATE sashfold_core sashfold_warnings)
if(SASHFOLD_DEV_BIN)
  # Written beside the old copy and renamed over it, so a copy that is
  # running keeps running. It finds themes/, assets/, dictionaries/,
  # wallpapers/ and weather/ one folder up, at the top of the tree.
  add_custom_command(TARGET sashfold POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/bin
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:sashfold> ${CMAKE_SOURCE_DIR}/bin/.sashfold.new
    COMMAND ${CMAKE_COMMAND} -E rename ${CMAKE_SOURCE_DIR}/bin/.sashfold.new ${CMAKE_SOURCE_DIR}/bin/sashfold
    VERBATIM)
endif()
if(MINGW)
  # Ship a binary that imports only OS libraries: the language runtime is
  # linked statically, so tools/pledge-check's allowlist stays kernel32+msvcrt.
  target_link_options(sashfold PRIVATE -static)
elseif(SASHFOLD_PORTABLE)
  # A Linux release binary: the C++ runtime linked in, so the tarball runs on
  # a distribution with an older libstdc++ than the one it was built against;
  # libc stays the system's, so the floor is the glibc of the build machine.
  target_link_options(sashfold PRIVATE -static-libstdc++ -static-libgcc)
endif()
if(SASHFOLD_PORTABLE AND (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR WIN32))
  # The build the downloads are made of replaces itself with a newer release
  # (ui/UpdatePackage.h). Every other build — a distribution's package, a
  # build tree — is left to whoever made it.
  target_compile_definitions(sashfold_core PUBLIC SASHFOLD_SELF_UPDATE=1)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The binary's own functions by name in its dynamic symbol table, so that
  # the stack the memory watch writes on its way out reads as functions in
  # the journal and not as offsets. Exports only; the imports the pledge
  # counts are what they were.
  set_target_properties(sashfold PROPERTIES ENABLE_EXPORTS ON)
endif()

# gen_font writes Sashfold Mono as a TrueType file: the reader fixture and the
# fuzzing seed. A build tool, never shipped.
# gen_std14_metrics measures the standard 14 fonts' widths from the URW base
# 35 into src/pdf/Std14Metrics.cpp (run by hand; the output is committed).
add_executable(gen_std14_metrics tools/gen-std14-metrics.cpp)
target_link_libraries(gen_std14_metrics PRIVATE sashfold_core sashfold_warnings)

add_executable(gen_font tools/gen-font.cpp)
target_link_libraries(gen_font PRIVATE sashfold_core sashfold_warnings)

# Sashfold Test Sans: a proportional face of plain boxes that gen_font makes
# at build time, for the tests of what is set in a proportional face — the
# same bytes on every machine, and no font file of anyone else's in the tree.
set(SASHFOLD_TEST_SANS ${CMAKE_BINARY_DIR}/SashfoldTestSans.ttf)
add_custom_command(OUTPUT ${SASHFOLD_TEST_SANS}
  COMMAND gen_font ${SASHFOLD_TEST_SANS} --test-sans
  DEPENDS gen_font
  COMMENT "Writing Sashfold Test Sans")
add_custom_target(sashfold_test_sans ALL DEPENDS ${SASHFOLD_TEST_SANS})

# sashfold100 writes the Sashfold 100 dashboard from the renders and reports
# that tools/sashfold100.sh leaves beside each page. A build tool, never shipped.
add_executable(sashfold100 tools/sashfold100.cpp)
target_link_libraries(sashfold100 PRIVATE sashfold_core sashfold_warnings)

# js_probe runs a script on the engine and shows the tree, the completion and
# the bytecode of every body the bytecode tier compiled (tools/js-probe.cpp).
# A build tool for the script engine's own work, never shipped.
add_executable(js_probe tools/js-probe.cpp)
target_link_libraries(js_probe PRIVATE sashfold_core sashfold_warnings)

# page_runner loads a browser engine's own page tests, which drive themselves
# through window.testRunner, and prints what each came to
# (tools/page-runner.cpp). A build tool, never shipped.
add_executable(page_runner tools/page-runner.cpp)
target_link_libraries(page_runner PRIVATE sashfold_core sashfold_warnings)

# realm_cost says what the script world costs to make — an engine, a page's
# realm, a frame, a parsed script — in time, memory and cells, with what was
# described against what was made at once (tools/realm-cost.cpp). A build
# tool, never shipped.
add_executable(realm_cost tools/realm-cost.cpp)
target_link_libraries(realm_cost PRIVATE sashfold_core sashfold_warnings)

# shape_probe shapes lines of text with the engine's shaper and prints the
# glyphs and positions, or how many lines a second it shapes
# (tools/shape-probe.cpp): what a comparison with another shaper reads.
add_executable(shape_probe tools/shape-probe.cpp)
target_link_libraries(shape_probe PRIVATE sashfold_core sashfold_warnings)

# pdf_probe opens a PDF with the engine's reader and prints what it found:
# version, pages and their boxes, the title, whether the file was rebuilt;
# --object N and --content P show an object and a page's decoded content
# (tools/pdf-probe.cpp). What tools/pdf-corpus.sh compares with pdfinfo.
add_executable(pdf_probe tools/pdf-probe.cpp)
target_link_libraries(pdf_probe PRIVATE sashfold_core sashfold_warnings)

# media_probe reads a media file's tracks as the engine does and runs its
# sound through the element's own decoder, mix-down and resampler, writing
# the samples out or comparing them with ffmpeg's (tools/media-probe.cpp).
add_executable(media_probe tools/media-probe.cpp)
target_link_libraries(media_probe PRIVATE sashfold_core sashfold_warnings)

# png_diff says where two pictures differ and whether that is only inside
# the boxes given (tools/png-diff.cpp): what a change to the chrome shows
# before its goldens are blessed. A build tool, never shipped.
add_executable(png_diff tools/png-diff.cpp)
target_link_libraries(png_diff PRIVATE sashfold_core sashfold_warnings)

# raster_bench plays a page's display list by the software player and on
# the GPU, and prints what each costs.
add_executable(raster_bench tools/raster-bench.cpp)
target_link_libraries(raster_bench PRIVATE sashfold_core sashfold_warnings)

# png_sheet lays pictures out on one labelled sheet (tools/png-sheet.cpp);
# tools/theme-sheet.sh feeds it the chrome under each of many themes, for
# judging a look by eye. A build tool, never shipped.
add_executable(png_sheet tools/png-sheet.cpp)
target_link_libraries(png_sheet PRIVATE sashfold_core sashfold_warnings)

# crypto_bench times the public-key operations a TLS connection performs
# (tools/crypto-bench.cpp). A build tool, never shipped.
add_executable(crypto_bench tools/crypto-bench.cpp)
target_link_libraries(crypto_bench PRIVATE sashfold_core sashfold_warnings)

# gen_bindings turns idl/*.idl into src/bindings/generated/*.gen.cpp: the
# interfaces, their tags and their reflected attributes (tools/gen-bindings.cpp).
# The output is committed; the bindings-regen target rewrites it and a test
# fails when it is stale. A build tool, never shipped.
add_executable(gen_bindings tools/gen-bindings.cpp)
target_link_libraries(gen_bindings PRIVATE sashfold_warnings)
add_custom_target(bindings-regen
  COMMAND gen_bindings ${CMAKE_SOURCE_DIR}/idl/html-elements.idl
    --output ${CMAKE_SOURCE_DIR}/src/bindings/generated/HtmlElements.gen.cpp
  DEPENDS gen_bindings
  COMMENT "Regenerating the bindings from idl/")

enable_testing()
add_subdirectory(tests)

# Every parser gets a harness (see fuzz/README.md), each libFuzzer's main
# over the instrumented build above.
if(SASHFOLD_FUZZ)
  function(sashfold_fuzzer stem)
    add_executable(fuzz_${stem} fuzz/${stem}.cpp fuzz/Options.cpp)
    target_link_libraries(fuzz_${stem} PRIVATE sashfold_core)
    target_compile_options(fuzz_${stem} PRIVATE -fsanitize=fuzzer)
    target_link_options(fuzz_${stem} PRIVATE -fsanitize=fuzzer)
  endfunction()
  sashfold_fuzzer(html_tokenizer)
  sashfold_fuzzer(html_tree)
  sashfold_fuzzer(css_tokenizer)
  sashfold_fuzzer(css_parser)
  sashfold_fuzzer(url)
  sashfold_fuzzer(inflate)
  sashfold_fuzzer(brotli)
  sashfold_fuzzer(http_response)
  sashfold_fuzzer(x509)
  sashfold_fuzzer(truetype)
  sashfold_fuzzer(otl)
  sashfold_fuzzer(png)
  sashfold_fuzzer(pdf)
  sashfold_fuzzer(gif)
  sashfold_fuzzer(webp)
  sashfold_fuzzer(animated)
  sashfold_fuzzer(jpeg)
  sashfold_fuzzer(bmp)
  sashfold_fuzzer(svg)
  sashfold_fuzzer(zip)
  sashfold_fuzzer(webm)
  sashfold_fuzzer(flac)
  sashfold_fuzzer(mp3)
  sashfold_fuzzer(ogg)
  sashfold_fuzzer(mp4)
  sashfold_fuzzer(h264)
  sashfold_fuzzer(vp9)
  sashfold_fuzzer(vp8)
  sashfold_fuzzer(http2)
  sashfold_fuzzer(websocket)
  sashfold_fuzzer(wasm)
  sashfold_fuzzer(regex)
  sashfold_fuzzer(script)
  sashfold_fuzzer(extension)
  sashfold_fuzzer(headers)
  sashfold_fuzzer(encodings)
  sashfold_fuzzer(page_drawn)
  sashfold_fuzzer(page_said)
  sashfold_fuzzer(page_line)
  # Its own copy of the engine, without the protection (see fuzz/tls.cpp),
  # stands before the library's.
  sashfold_fuzzer(tls)
  target_sources(fuzz_tls PRIVATE src/net/tls/Tls13.cpp)
  target_compile_definitions(fuzz_tls PRIVATE SASHFOLD_FUZZ_HARNESS SASHFOLD_UNPROTECTED_TLS_FOR_FUZZING)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    sashfold_fuzzer(dbus)
    sashfold_fuzzer(xkb)
  endif()
endif()
