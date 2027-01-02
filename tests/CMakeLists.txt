add_library(sashfold_test_support INTERFACE)
target_include_directories(sashfold_test_support INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

function(sashfold_test name)
  add_executable(${name} ${name}.cpp)
  target_link_libraries(${name} PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
  add_test(NAME ${name} COMMAND ${name})
endfunction()

sashfold_test(test_bitmap)
sashfold_test(test_wire)
sashfold_test(test_page_news)
sashfold_test(test_page_drawn)
sashfold_test(test_page_beginning)
sashfold_test(test_loader_door)
sashfold_test(test_page_said)
sashfold_test(test_files_door)
sashfold_test(test_databases_door)
sashfold_test(test_capture_door)
sashfold_test(test_websocket)
sashfold_test(test_memory_watch)
sashfold_test(test_icons)
sashfold_test(test_font)
sashfold_test(test_gif)
add_executable(test_animated_image test_animated_image.cpp)
target_link_libraries(test_animated_image PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_animated_image COMMAND test_animated_image ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/animated)
sashfold_test(test_bmp)
sashfold_test(test_exif)
sashfold_test(test_icc)
sashfold_test(test_exact_coverage)
sashfold_test(test_pdf_tiles)
sashfold_test(test_picture_decodes)
sashfold_test(test_frames)
sashfold_test(test_a11y)
sashfold_test(test_a11y_copy)
sashfold_test(test_filters)
sashfold_test(test_csp)
sashfold_test(test_profile)
# Each tab's page on a thread of its own: the shell that keeps the chrome is
# held by no page, by a wall-clock band.
sashfold_test(test_page_threads)
sashfold_test(test_held_file)
# A frame as layers: the software compositor, the shaders, and the
# compositor on the GPU held to the software one where the machine has a
# Vulkan device (SASHFOLD_REQUIRE_GPU=1 makes having none a failure).
sashfold_test(test_gpu_compositor)
# The display list played on the GPU, held to the software player (the same
# rule for a machine with no Vulkan device).
sashfold_test(test_gpu_raster)
# The shading language compiler, with no GPU: what compiles, what links,
# where a program's uniforms are, and garbage answered in bounded time.
# tools/glsl-validate.sh hands the modules it writes to spirv-val.
sashfold_test(test_glsl)
sashfold_test(test_svg)
# The XML parser: well-formed documents, what is refused and where.
sashfold_test(test_xml)
# SMIL animation: timing, events, the sandwich, attributes and properties.
sashfold_test(test_smil)
# The generated bindings must be what the IDL generates: regenerate with
# the bindings-regen target when this fails.
add_test(NAME bindings_generated_current
  COMMAND gen_bindings ${CMAKE_SOURCE_DIR}/idl/html-elements.idl
    --check ${CMAKE_SOURCE_DIR}/src/bindings/generated/HtmlElements.gen.cpp)
add_executable(test_jpeg test_jpeg.cpp)
target_link_libraries(test_jpeg PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_jpeg COMMAND test_jpeg)
add_executable(test_webp test_webp.cpp)
target_link_libraries(test_webp PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_webp COMMAND test_webp ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/webp)
add_executable(test_png test_png.cpp)
target_link_libraries(test_png PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_png COMMAND test_png ${CMAKE_CURRENT_SOURCE_DIR}/goldens ${CMAKE_CURRENT_SOURCE_DIR}/shell/goldens)
sashfold_test(test_json)
sashfold_test(test_html_tokenizer)
sashfold_test(test_encoding)
sashfold_test(test_css_tokenizer)
sashfold_test(test_css_parser)
sashfold_test(test_css_selectors)
sashfold_test(test_selector_names)
sashfold_test(test_style_resolver)
# Its cases are each a page checked whole after every one of hundreds of
# changes: most of a minute on one thread, so they run as parts side by side
# (the program alone, with no argument, runs them all).
# The page's fixed boxes painted apart, for the window to scroll the page
# under them.
add_executable(test_fixed_apart test_fixed_apart.cpp)
target_link_libraries(test_fixed_apart PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_fixed_apart COMMAND test_fixed_apart)

# Restyles that only paint: the boxes as laid out take them.
add_executable(test_paint_only_restyle test_paint_only_restyle.cpp)
target_link_libraries(test_paint_only_restyle PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_paint_only_restyle COMMAND test_paint_only_restyle)

sashfold_test(test_style_sharing)

add_executable(test_incremental_restyle test_incremental_restyle.cpp)
target_link_libraries(test_incremental_restyle PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
foreach(part RANGE 1 6)
  add_test(NAME test_incremental_restyle_${part} COMMAND test_incremental_restyle ${part} 6)
endforeach()
sashfold_test(test_animations)
sashfold_test(test_stylesheets)
sashfold_test(test_source_set)
sashfold_test(test_floats)
sashfold_test(test_flex)
sashfold_test(test_grid)
sashfold_test(test_table)
sashfold_test(test_container_queries)
sashfold_test(test_backgrounds)
sashfold_test(test_effects)
sashfold_test(test_display_list)
sashfold_test(test_css_math)
sashfold_test(test_masks)
sashfold_test(test_transforms)
sashfold_test(test_round_rect)
sashfold_test(test_first_letter)
sashfold_test(test_line_wrap)
sashfold_test(test_forms)
sashfold_test(test_focus)
sashfold_test(test_reader)
# The bidirectional algorithm. Its own conformance files are 15 MB, so
# they are downloaded rather than committed (tools/ucd-fetch.sh); with no
# checkout at ucd/ the test runs its hand-written cases alone.
add_executable(test_bidi test_bidi.cpp)
target_link_libraries(test_bidi PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
if(EXISTS ${CMAKE_SOURCE_DIR}/ucd/BidiCharacterTest.txt)
  add_test(NAME test_bidi COMMAND test_bidi
    ${CMAKE_SOURCE_DIR}/ucd/BidiCharacterTest.txt
    ${CMAKE_SOURCE_DIR}/ucd/BidiTest.txt)
else()
  add_test(NAME test_bidi COMMAND test_bidi)
endif()
# Line breaking, the same way: LineBreakTest.txt is fetched, not vendored.
add_executable(test_line_break test_line_break.cpp)
target_link_libraries(test_line_break PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
if(EXISTS ${CMAKE_SOURCE_DIR}/ucd/LineBreakTest.txt)
  add_test(NAME test_line_break COMMAND test_line_break ${CMAKE_SOURCE_DIR}/ucd/LineBreakTest.txt)
else()
  add_test(NAME test_line_break COMMAND test_line_break)
endif()
add_executable(test_word_break test_word_break.cpp)
target_link_libraries(test_word_break PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
if(EXISTS ${CMAKE_SOURCE_DIR}/ucd/WordBreakTest.txt)
  add_test(NAME test_word_break COMMAND test_word_break ${CMAKE_SOURCE_DIR}/ucd/WordBreakTest.txt)
else()
  add_test(NAME test_word_break COMMAND test_word_break)
endif()
sashfold_test(test_unicode)
sashfold_test(test_data_url)
sashfold_test(test_cookies)
sashfold_test(test_hsts)
sashfold_test(test_confine)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  sashfold_test(test_doorkeeper)
  sashfold_test(test_page_process)
  sashfold_test(test_page_line)
  sashfold_test(test_page_tree)
endif()
sashfold_test(test_dbus)
sashfold_test(test_atspi)
# The release check and its unpacking; the folder holds archives as GNU tar
# writes them.
sashfold_test(test_spell_service)
add_executable(test_update_package test_update_package.cpp)
target_link_libraries(test_update_package PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_update_package COMMAND test_update_package ${CMAKE_CURRENT_SOURCE_DIR}/update)
sashfold_test(test_cache)
sashfold_test(test_connections)
sashfold_test(test_proxy)
sashfold_test(test_http_auth)
sashfold_test(test_downloads)
sashfold_test(test_font_manager)
sashfold_test(test_shaped_text)
sashfold_test(test_font_features)

# The script engine.
sashfold_test(test_js_lexer)
sashfold_test(test_js_regex)
sashfold_test(test_js_heap)
sashfold_test(test_js_value)
sashfold_test(test_js_vm_frames)
sashfold_test(test_js_graph)
sashfold_test(test_js_vm_ops)
sashfold_test(test_js_lazy)
sashfold_test(test_js_lazy_parse)
sashfold_test(test_js_shapes)
sashfold_test(test_js_ic)
sashfold_test(test_js_keyed)
sashfold_test(test_assembler)
sashfold_test(test_assembler_a64)
add_executable(test_js_jit test_js_jit.cpp)
target_link_libraries(test_js_jit PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
# (A test for each way the machine code is written, so that they run side by side.)
foreach(part off eager tiered onepass graph)
  add_test(NAME test_js_jit_${part} COMMAND test_js_jit ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/jit ${part})
endforeach()
# The check on a cell value's address, turned on in every build: linked to
# nothing of the engine's, whose files have the check as their build has it.
add_executable(test_js_value_checks test_js_value_checks.cpp)
target_include_directories(test_js_value_checks PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(test_js_value_checks PRIVATE sashfold_warnings sashfold_test_support)
add_test(NAME test_js_value_checks COMMAND test_js_value_checks)
sashfold_test(test_js_objects)
sashfold_test(test_js_parser)
sashfold_test(test_js_scopes)
sashfold_test(test_js_slots)
sashfold_test(test_js_interpreter)
sashfold_test(test_js_runtime)
sashfold_test(test_js_strings)
sashfold_test(test_js_array)
sashfold_test(test_js_string)
sashfold_test(test_js_number)
sashfold_test(test_js_json)
sashfold_test(test_js_date)
sashfold_test(test_js_script_preparer)
sashfold_test(test_js_iterator)
sashfold_test(test_js_destructuring)
sashfold_test(test_js_class)
sashfold_test(test_js_collections)
sashfold_test(test_js_promise)
sashfold_test(test_js_generator)
sashfold_test(test_js_realm)
sashfold_test(test_js_async)
sashfold_test(test_js_typed_array)
sashfold_test(test_js_module)
sashfold_test(test_js_proxy)
sashfold_test(test_js_bigint)
sashfold_test(test_js_intl)
sashfold_test(test_js_tz_database)
sashfold_test(test_crypto)
# Security keys (src/auth): CBOR and COSE, CTAPHID, CTAP2 and U2F against the
# software authenticator of tests/SoftAuthenticator.h.
sashfold_test(test_auth_cbor)
sashfold_test(test_auth_hid)
sashfold_test(test_auth_vectors)
sashfold_test(test_auth_ctap2)
sashfold_test(test_auth_u2f)
sashfold_test(test_auth_client)
sashfold_test(test_auth_extensions)
sashfold_test(test_auth_hidraw)
sashfold_test(test_auth_fuzz)
sashfold_test(test_auth_credmgmt)
# Web Authentication's script interface on those keys (bindings/WebAuthn.cpp).
sashfold_test(test_webauthn)
sashfold_test(test_bindings)
# A reader's keys on a page with no window (bindings/Driver.cpp).
sashfold_test(test_input_driver)
sashfold_test(test_realm_lazy)
sashfold_test(test_canvas)
sashfold_test(test_workers)
sashfold_test(test_indexeddb)

add_executable(test_box test_box.cpp)
target_link_libraries(test_box PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_box COMMAND test_box)

add_executable(test_frame_download test_frame_download.cpp)
target_link_libraries(test_frame_download PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_frame_download COMMAND test_frame_download)

add_executable(test_theme test_theme.cpp)
target_link_libraries(test_theme PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_theme COMMAND test_theme ${CMAKE_SOURCE_DIR}/themes/default.json
  ${CMAKE_SOURCE_DIR}/themes/high-contrast.json ${CMAKE_SOURCE_DIR}/themes/light.json
  ${CMAKE_SOURCE_DIR}/themes/nord.json ${CMAKE_SOURCE_DIR}/themes/solarized-dark.json)
add_executable(test_zip test_zip.cpp)
target_link_libraries(test_zip PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_zip COMMAND test_zip ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/themes)
sashfold_test(test_audio)
sashfold_test(test_capture)
add_executable(test_webm test_webm.cpp)
target_link_libraries(test_webm PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_webm COMMAND test_webm ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/media)
add_executable(test_mp4 test_mp4.cpp)
target_link_libraries(test_mp4 PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_mp4 COMMAND test_mp4 ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/media/mp4)
add_executable(test_eme test_eme.cpp)
target_link_libraries(test_eme PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
# The second folder is the web-platform-tests' encrypted content, compared when it is checked out.
add_test(NAME test_eme COMMAND test_eme ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/media/eme ${CMAKE_SOURCE_DIR}/wpt/encrypted-media/content)
sashfold_test(test_eme_playback)
add_executable(test_aac test_aac.cpp)
target_link_libraries(test_aac PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_aac COMMAND test_aac ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/media/aac)
add_executable(test_flac test_flac.cpp)
target_link_libraries(test_flac PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_flac COMMAND test_flac ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/media/flac)
add_executable(test_vorbis test_vorbis.cpp)
target_link_libraries(test_vorbis PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_vorbis COMMAND test_vorbis ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/media/ogg)
add_executable(test_webaudio test_webaudio.cpp)
target_link_libraries(test_webaudio PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_webaudio COMMAND test_webaudio)
add_executable(test_mp3 test_mp3.cpp)
target_link_libraries(test_mp3 PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_mp3 COMMAND test_mp3 ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/media/mp3)
add_executable(test_sbr test_sbr.cpp)
target_link_libraries(test_sbr PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_sbr COMMAND test_sbr ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/media/sbr)
add_executable(test_h264 test_h264.cpp)
target_link_libraries(test_h264 PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_h264 COMMAND test_h264 ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/media/mp4)
# It loads the GPU drivers, whose own leaks lsan-suppressions.txt names.
set_tests_properties(test_h264 PROPERTIES ENVIRONMENT "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan-suppressions.txt")
# The RFC 8251 test vectors, when tools/opus-vectors-fetch.sh has fetched them.
add_executable(test_opus test_opus.cpp)
target_link_libraries(test_opus PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_opus COMMAND test_opus ${CMAKE_SOURCE_DIR}/opus-vectors)
sashfold_test(test_vp8)
sashfold_test(test_vp9)
sashfold_test(test_video)
# They load the GPU drivers, whose own leaks lsan-suppressions.txt names
# (test_bindings plays a video).
set_tests_properties(test_vp9 test_video test_bindings PROPERTIES ENVIRONMENT "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan-suppressions.txt")
# A video shown apart from its page's painting: the clock, the pipeline that
# follows it, the place the painting leaves open, and the compositor — by
# wall-clock bands, with a decoder of the test's own (no hardware needed).
# (And a picture that moves, played by the page or as one of the
# compositor's layers: it reads the animated fixtures.)
add_executable(test_video_layer test_video_layer.cpp)
target_link_libraries(test_video_layer PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_video_layer COMMAND test_video_layer ${CMAKE_CURRENT_SOURCE_DIR}/fixtures)
add_executable(test_theme_import test_theme_import.cpp)
target_link_libraries(test_theme_import PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_theme_import COMMAND test_theme_import ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/themes
  ${CMAKE_SOURCE_DIR}/themes/light.json)
add_executable(test_extensions test_extensions.cpp)
target_link_libraries(test_extensions PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_extensions COMMAND test_extensions ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extensions
  ${CMAKE_BINARY_DIR}/test-extensions-store)
# A native messaging host of the tests' own, and the test that starts it.
add_executable(native_host_echo native_host_echo.cpp)
target_link_libraries(native_host_echo PRIVATE sashfold_warnings)
add_executable(test_native_messaging test_native_messaging.cpp)
target_link_libraries(test_native_messaging PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_dependencies(test_native_messaging native_host_echo)
add_test(NAME test_native_messaging COMMAND test_native_messaging ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extensions
  $<TARGET_FILE:native_host_echo> ${CMAKE_BINARY_DIR}/test-native-messaging)
add_executable(test_extension_requests test_extension_requests.cpp)
target_link_libraries(test_extension_requests PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_extension_requests COMMAND test_extension_requests ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extensions
  ${CMAKE_BINARY_DIR}/test-extension-requests-store)
add_executable(test_extension_loader test_extension_loader.cpp)
target_link_libraries(test_extension_loader PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_extension_loader COMMAND test_extension_loader ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extensions
  ${CMAKE_BINARY_DIR}/test-extension-loader-store)
add_executable(test_theme_gallery test_theme_gallery.cpp)
target_link_libraries(test_theme_gallery PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_theme_gallery COMMAND test_theme_gallery ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/themes)
sashfold_test(test_touch)
sashfold_test(test_bookmarks)
sashfold_test(test_history)
sashfold_test(test_search)
sashfold_test(test_settings)
sashfold_test(test_newtab)
add_executable(test_weather test_weather.cpp)
target_link_libraries(test_weather PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_weather COMMAND test_weather ${CMAKE_SOURCE_DIR}/weather)
sashfold_test(test_sites)
sashfold_test(test_download_bar)
sashfold_test(test_downloads_list)
sashfold_test(test_download_manager)
sashfold_test(test_update_check)
sashfold_test(test_bookmark_sources)
sashfold_test(test_window_events)
sashfold_test(test_script_worlds)
sashfold_test(test_window_placement)
sashfold_test(test_fetch_pool)
sashfold_test(test_preload_scanner)
sashfold_test(test_prefetch)
sashfold_test(test_cross_origin)
sashfold_test(test_navigation)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The Wayland window's two halves that need no compositor: the wire
  # client over a socketpair, and the xkb keymap parser over keymaps
  # libxkbcommon compiled.
  sashfold_test(test_wayland)
  add_executable(test_xkb test_xkb.cpp)
  target_link_libraries(test_xkb PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
  add_test(NAME test_xkb COMMAND test_xkb ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/xkb)
endif()

# The shell, driven headlessly by --script on every OS: chrome goldens are
# byte-identical because every pixel is ours.
add_test(NAME shell_smoke
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/smoke.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_forms
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/forms.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_selects
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/selects.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_controls
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/controls.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_progress
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/progress.script)
add_test(NAME shell_progress_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/progress.script)
set_tests_properties(shell_progress_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
add_test(NAME shell_activation
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/activation.script)
add_test(NAME shell_activation_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/activation.script)
add_test(NAME shell_hover
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/hover.script)
add_test(NAME shell_hover_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/hover.script)
add_test(NAME shell_switch
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/switch.script)
add_test(NAME shell_switch_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/switch.script)
add_test(NAME shell_storage_shared
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/storage-shared.script)
add_test(NAME shell_storage_shared_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/storage-shared.script)
add_test(NAME shell_direction
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/direction.script)
add_test(NAME shell_direction_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/direction.script)
set_tests_properties(shell_storage_shared_threads shell_direction_threads shell_activation_threads shell_switch_threads shell_hover_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
add_test(NAME shell_top_layer
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/top-layer.script)
add_test(NAME shell_clicks
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/clicks.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_pickers_told
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/pickers-told.script)
add_test(NAME shell_field_message
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/field-message.script)
# A video's frames painted alone; it stops, passing, without a video decoder.
add_test(NAME shell_video
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/video.script)
set_tests_properties(shell_video PROPERTIES ENVIRONMENT
  "SASHFOLD_MEDIA=1;LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan-suppressions.txt")
add_test(NAME shell_video_mp4
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/video-mp4.script)
set_tests_properties(shell_video_mp4 PROPERTIES ENVIRONMENT
  "SASHFOLD_MEDIA=1;LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan-suppressions.txt")
# A media element's own controls: played, paused, muted and sought by
# mouse and keyboard, a video sent full screen. No sound server: silent.
add_test(NAME shell_media_controls
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/media-controls.script)
set_tests_properties(shell_media_controls PROPERTIES ENVIRONMENT
  "PULSE_SERVER=unix:/nonexistent/sashfold-test;SASHFOLD_MEDIA_SILENT=1;LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan-suppressions.txt")
# A page's element full screen: refused without a click, granted at one, left at Esc.
add_test(NAME shell_fullscreen
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/fullscreen.script)
# A page's notifications: the question in its bar, the reader's answer kept,
# a notice shown, replaced, pressed, closed and dismissed.
add_test(NAME shell_notifications
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/notifications.script)
# A page's Web Authentication request and its sheet: every state, with
# software security keys a program of the tests' own plugs into the window
# (the shipped browser cannot make one).
add_executable(shell_webauthn shell_webauthn.cpp)
target_link_libraries(shell_webauthn PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_executable(shell_sites shell_sites.cpp)
target_link_libraries(shell_sites PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME shell_sites
  COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/sites.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
    --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509)
# A certificate's warning in the tab's history.
add_test(NAME shell_warnings
  COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/warnings.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
    --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509)
# What a site's pages share, and that another container's do not.
add_test(NAME shell_capture
  COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/capture.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
    --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509)
add_test(NAME shell_capture_frames
  COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/capture-frames.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
    --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509)
# What a site's pages share, and that another container's do not.
add_test(NAME shell_partitions
  COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/partitions.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
    --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509)
# And what a site keeps in another site's page, apart from its own.
add_test(NAME shell_stores
  COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/stores.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
    --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509)
# What a page is told sent the reader there.
add_test(NAME shell_referrers
  COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/referrers.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
    --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509)
# An engine for each site's pages.
add_test(NAME shell_site_engines
  COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/site-engines.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
    --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509 --threads)
set_tests_properties(shell_site_engines PROPERTIES ENVIRONMENT "SASHFOLD_SITE_ENGINES=1;SASHFOLD_PAGE_PROCESS=1")
# The sheet a page's question is shown on, over pages on threads of their own.
add_test(NAME shell_dialogs_sheet
  COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/dialogs-sheet.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
    --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509 --threads)
# A proxy that wants signing in to, which the program itself is, answered
# by a real extension's listener: also with each page's engine on a thread.
add_executable(shell_proxy_signin shell_proxy_signin.cpp)
target_link_libraries(shell_proxy_signin PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME shell_proxy_signin
  COMMAND shell_proxy_signin --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/proxy-signin.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json)
# A site that wants signing in to, which the program itself is: what is asked
# and sent, by answers a script planned; and the sheet the reader types into,
# over pages on threads of their own.
add_executable(shell_site_signin shell_site_signin.cpp)
target_link_libraries(shell_site_signin PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME shell_site_signin
  COMMAND shell_site_signin --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/site-signin.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json)
add_test(NAME shell_site_signin_sheet
  COMMAND shell_site_signin --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/site-signin-sheet.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json --threads)
# (A window that waits for a page that waits for the reader never ends.)
set_tests_properties(shell_site_signin_sheet PROPERTIES TIMEOUT 120)
# And where each site's page is another engine: the one before is shown until it comes.
add_test(NAME shell_site_signin_sheet_sites
  COMMAND shell_site_signin --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/site-signin-sheet.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json --threads)
set_tests_properties(shell_site_signin_sheet_sites PROPERTIES TIMEOUT 120 ENVIRONMENT "SASHFOLD_SITE_ENGINES=1;SASHFOLD_PAGE_PROCESS=1")
# What a site answers with, rewritten by a real extension on its way to the
# page; the program is the sites.
add_executable(shell_response_filters shell_response_filters.cpp)
target_link_libraries(shell_response_filters PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME shell_response_filters
  COMMAND shell_response_filters --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/response-filters.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json)
add_test(NAME shell_webauthn
  COMMAND shell_webauthn --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/webauthn.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json)
# The main menu's key settings, by the same program: PIN set and changed,
# passkeys listed and deleted, every error a key gives.
add_test(NAME shell_keysettings
  COMMAND shell_webauthn --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/keysettings.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json)
# Typing into rich text: the caret placed by a click, keys made edits the
# page hears and may cancel, paragraphs split and joined, the arrows,
# Shift, Ctrl+A, and the page's getSelection() following the reader's.
add_test(NAME shell_contenteditable
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/contenteditable.script)
# Drag and drop in the page: an element made draggable, the events and the
# store's modes, the cursor, Escape; text moved between editors, a link
# dropped into one, undo.
add_test(NAME shell_drag_drop
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/drag-drop.script)
# Editors inside frames (an iframe's contenteditable, a designMode
# document): the caret, typing, selecting, the clipboard between frames,
# an input method.
add_test(NAME shell_editing_frames
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/editing-frames.script)
# An input method composing in a rich editor: the text in the DOM as it
# changes, the composition events, commit, cancel, a key, undo.
add_test(NAME shell_ime_editing
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/ime-editing.script)
# Spelling in text fields: misspelled words marked (not the one typed), their
# menu's spellings and Add to dictionary, spellcheck=false honored.
add_test(NAME shell_spelling
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/spelling.script)
add_test(NAME shell_spelling_editor
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/spelling-editor.script)
add_test(NAME shell_spelling_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/spelling.script)
add_test(NAME shell_spelling_editor_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/spelling-editor.script)
set_tests_properties(shell_spelling_threads shell_spelling_editor_threads PROPERTIES ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
# A PDF in a tab: the viewer's pages drawn, title and count, find through
# its text layer, the page field, a link inside the document, zoom keys.
add_test(NAME shell_pdf_viewer
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/pdf-viewer.script)
# Check boxes and radio buttons: set before their click event, input and
# change after it, set back when the page cancels the click.
add_test(NAME shell_checkbox_activation
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/checkbox-activation.script)
# The reader's focus moves and text edits as events: focus and blur on a
# press and on Tab, through a shadow host, and change when an edited field
# is left or Enter is pressed in it.
add_test(NAME shell_field_focus_events
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/field-focus-events.script)
# A PDF form: fields as the viewer's controls, typed into, a check box
# pressed and redrawn by the page, the download with the values in it.
add_test(NAME shell_pdf_form
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/pdf-form.script)
# A comb field typed full: a character a cell where the written appearance
# puts it, never scrolled, the character past MaxLen refused.
add_test(NAME shell_pdf_comb
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/pdf-comb.script)
# A form's scripts: open action, calculations in /CO order with formats,
# keystroke filters, a refused range's alert, show/hide, reset, download.
add_test(NAME shell_pdf_scripts
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/pdf-scripts.script)
# A hostile form's scripts: no page, network or storage in reach; an
# endless loop stopped while the viewer answers; a memory bomb contained.
add_test(NAME shell_pdf_scripts_hostile
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/pdf-scripts-hostile.script)
# A PDF in an iframe, an embed and an object: the viewer in each, drawn.
add_test(NAME shell_pdf_frames
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/pdf-frames.script)
# inert: out of the pointer's, focus's, find's and selection's reach.
add_test(NAME shell_inert
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/inert.script)
# Tab and Shift+Tab through a page's focusable areas (shadow trees, nested
# frames, radio groups, tabindex) and the toolbar's buttons, round and back.
add_test(NAME shell_focus_order
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/focus-order.script)
# The events of a keyboard focus move (order, relatedTarget, hasFocus across
# a frame) and the focus fixups: an element removed, one no longer focusable.
add_test(NAME shell_focus_events
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/focus-events.script)
# Keyboard activation: Enter and Space on buttons, links (Ctrl+Enter a tab
# of its own), summaries, a submit button; arrows in a focused scroll box.
add_test(NAME shell_focus_activation
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/focus-activation.script)
# The focus ring's look: the accent and a white edge, from the keyboard only.
add_test(NAME shell_focus_ring
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/focus-ring.script)
# The keys a page hears: letters, digits, punctuation (key, code, keyCode).
add_test(NAME shell_key_events
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/key-events.script)
# Drags from other programs: files shown as Files while moving and read in
# drop, a file input given them, text dropped into a field.
# The window's own file chooser, where the desktop has none.
add_test(NAME shell_own_chooser
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/own-chooser.script)
add_test(NAME shell_os_drag
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/os-drag.script)
add_test(NAME shell_os_drag_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/os-drag.script)
set_tests_properties(shell_os_drag_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
# A page's drag that leaves the window: handed to the desktop, and ended there.
add_test(NAME shell_drag_out
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/drag-out.script)
# A picture pasted from another program: a file of the paste's clipboardData.
add_test(NAME shell_paste_picture
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/paste-picture.script)
# File inputs: the chooser opened by a press or a script's click() in a
# gesture, the files as Files with input and change, cancel, the value,
# the accept filters, the control drawn with what was chosen.
add_test(NAME shell_file_input
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/file-input.script)
add_test(NAME shell_file_input_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/file-input.script)
set_tests_properties(shell_file_input_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
# Text fields as a reader edits them: the caret where a press lands,
# Shift and the arrows, a double press, a drag, typing over a selection,
# undo, the clipboard's part of the value, word deletes, a textarea's
# wrapped lines; the page hears beforeinput, input and select.
add_test(NAME shell_fields
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/fields.script)
# autofocus: the first field that can take the focus takes it at load,
# a later insertion while nothing has it, never over a page's own focus.
add_test(NAME shell_autofocus
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/autofocus.script)
# The caret blinks as the desktop has it: half periods, shown again by a
# key, at rest after the timeout, none in a window behind another.
add_test(NAME shell_caret_blink
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/caret-blink.script)
# The clipboard in rich text: markup copied and pasted between editors,
# Ctrl+Shift+V as text, the page's copy/cut/paste listeners first, and
# pasted markup cleaned of scripts and handlers.
add_test(NAME shell_clipboard_editing
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/clipboard-editing.script)
# An <img>'s load and error events in tasks of their own, a new src heard
# of again, and `complete` false while a picture is on its way.
add_test(NAME shell_image_events
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/image-events.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# The page's own load event comes after its pictures'.
add_test(NAME shell_load_pictures
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/load-pictures.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# A stylesheet link's load and error events, in tasks of their own, once
# for each sheet it names.
add_test(NAME shell_link_events
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/link-events.script)
# A fetched stylesheet's bytes are decoded once for the page, however
# often a script's added sheets have its stylesheets collected again.
add_test(NAME shell_sheet_cache
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/sheet-cache.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# A page's fonts are fetched when its text first needs them: the counts are
# of that, so the test runs with fonts on demand whatever the run's mode.
add_test(NAME shell_fonts_on_demand
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/fonts-on-demand.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_fonts_on_demand PROPERTIES ENVIRONMENT "SASHFOLD_LAZY=1")
# The resize band along a shell-drawn frame's edges shows the arrows.
add_test(NAME shell_resize_band
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/resize-band.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# The pointer's shape over a page: the cursor property, and auto by what is there.
add_test(NAME shell_cursor
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/cursor.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_selection
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/selection.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# user-select: unselectable text left out of selections and the clipboard,
# no selection begun on it, no I-beam over it; user-select: all as a whole.
# A double press on a page's words selects a word, a triple the paragraph.
add_test(NAME shell_select_units
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/select-units.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_user_select
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/user-select.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_find
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/find.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_reader
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/reader.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_hints
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/hints.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_devtools
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/devtools.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_scroll
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/scroll.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# An anchored box follows its anchor through a pane the reader wheels, and
# takes its fallback place when the first no longer fits.
add_test(NAME shell_anchored
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/anchored.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_frames
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/frames.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_windows
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/windows.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_windows_tied
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/windows-tied.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_perf
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/perf.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_pictures
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/pictures.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_scripting
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/scripting.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_favicon
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/favicon.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_newtab
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_newtab_customize
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-customize.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_newtab_pictures
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-pictures.script
    --theme ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-theme.json
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_blocking
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/blocking.script
    --blocklists ${CMAKE_CURRENT_SOURCE_DIR}/shell/blocklists
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_csp
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/csp.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_session
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/session.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_containers
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/containers.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_origin_files
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/origin-files.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_origin_files_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/origin-files.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_origin_files_threads PROPERTIES ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
add_test(NAME shell_indexeddb
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/indexeddb.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_indexeddb_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/indexeddb.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_indexeddb_threads PROPERTIES ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
add_test(NAME shell_palette
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/palette.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_update_notice
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/update-notice.script)
add_test(NAME shell_menus
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/menus.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_tokens
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/tokens.script
    --theme ${CMAKE_CURRENT_SOURCE_DIR}/shell/tokens-theme.json
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_frame
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/frame.script
    --theme ${CMAKE_CURRENT_SOURCE_DIR}/shell/frame-theme.json
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_newtab_colors
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-colors.script
    --theme ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-colors-theme.json
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_theme_import
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/theme-import.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_themes_page
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/themes-page.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_theme_download
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/theme-download.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# And with the page on a thread of its own: the window makes the theme and
# puts it on, and the page only hands the file over.
add_test(NAME shell_theme_download_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/theme-download.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_theme_download_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
add_test(NAME shell_status
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/status.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_resize
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/resize.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_bookmarks
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/bookmarks.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_modal
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/modal.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_wheel
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/wheel.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_bookmarks_drag
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/bookmarks-drag.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# A menu with more rows than the window has room for: where it hangs, and
# how it is scrolled.
add_test(NAME shell_menu_scroll
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/menu-scroll.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_bookmarks_manager
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/bookmarks-manager.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_bookmarks_theme
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/bookmarks-theme.script
    --theme ${CMAKE_CURRENT_SOURCE_DIR}/shell/frame-theme.json
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_downloads_over_bar
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/downloads-over-bar.script
    --theme ${CMAKE_CURRENT_SOURCE_DIR}/shell/animated-theme.json
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_animated_theme
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/animated-theme.script
    --theme ${CMAKE_CURRENT_SOURCE_DIR}/shell/animated-theme.json
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# The new-tab page's wallpaper, as its cog sets it: one of Sashfold's own at
# random for each tab, one of them by name, a picture or a folder of the
# reader's through the file chooser, or none.
add_test(NAME shell_newtab_wallpaper
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-wallpaper.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_newtab_wallpaper_sets
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-wallpaper-sets.script)
# A video for the wallpaper: it plays, begins again at its end, and stands
# still while the page is behind another tab or the window out of sight.
add_test(NAME shell_newtab_video
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-video.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_newtab_video PROPERTIES ENVIRONMENT
  "SASHFOLD_MEDIA=1;LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan-suppressions.txt")
# What a page is told of whether it can be seen.
add_test(NAME shell_visibility
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/visibility.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_visibility_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/visibility.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_visibility_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
# A page nobody can see: no frames, timers on whole seconds.
add_test(NAME shell_unseen
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/unseen.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_unseen_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/unseen.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_unseen_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
# The new-tab page's clocks for other places: added by a city's or a zone's
# name, four at most, taken away again, and ticking with the page's own.
add_test(NAME shell_newtab_clocks
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-clocks.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# The cog's panel in a short window: its rows scroll under its title and
# over its Done button, and stay where they were after a choice.
add_test(NAME shell_newtab_panel
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-panel.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# The new-tab page's widgets: put on the page from its panel, used on the
# page, kept in the profile, and the focus timer's notice.
add_test(NAME shell_newtab_widgets
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-widgets.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_newtab_widgets_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-widgets.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_newtab_widgets_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
# The weather widget: a place looked for, chosen and kept, its forecast, and
# what the page says when there is none to be had.
add_test(NAME shell_newtab_weather
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-weather.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_newtab_weather_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-weather.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_newtab_weather_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
# What pages ask the reader, answered as the script plans.
add_test(NAME shell_dialogs
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/dialogs.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# A page's pictures that move — animated GIF, PNG and WebP, as an <img> and
# as a background — each frame in its time, painted where it lies with no
# layout; none for a picture out of view, a tab not shown or a window not
# seen.
add_test(NAME shell_moving_pictures
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/moving-pictures.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# And those that are more than one opaque rectangle on the page: one that
# lets the page through, one tiled, one faded, one turned.
add_test(NAME shell_moving_pictures_laid
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/moving-pictures-laid.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_moving_pictures_laid_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/moving-pictures-laid.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# The same with each page on a thread of its own, as a window has them: a
# moving picture is then one of the page's compositor's layers, and its
# frames cost the page's thread nothing.
add_test(NAME shell_moving_pictures_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/moving-pictures.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_newtab_wallpaper_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/newtab-wallpaper.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_moving_pictures_threads shell_moving_pictures_laid_threads shell_newtab_wallpaper_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
add_test(NAME shell_addresses
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/addresses.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_pointing
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/pointing.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_pointer_events
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/pointer-events.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_tabs
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/tabs.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_loading
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/loading.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_zoom
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/zoom.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_page_history
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/page-history.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_page_history_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/page-history.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_page_history_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
add_test(NAME shell_history
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/history.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_suggestions
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/suggestions.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_downloads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/downloads.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# The browser's own pages and the web's in one tab: as they are by default, and
# with an engine for each kind.
add_test(NAME shell_page_kinds
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/page-kinds.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads-kinds)
add_test(NAME shell_page_kinds_apart
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/page-kinds.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads-kinds-apart)
set_tests_properties(shell_page_kinds_apart PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1;SASHFOLD_PAGE_PROCESS=1;SASHFOLD_PAGE_PROBE=1")
# And with the web's pages in a process of their own, which a script sees into
# only by asking (SASHFOLD_PAGE_PROBE).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  foreach(script clicks fields file-input selects spelling focus-events find pdf-viewer progress)
    string(REPLACE "-" "_" name ${script})
    add_test(NAME shell_${name}_away
      COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/${script}.script
        --downloads ${CMAKE_BINARY_DIR}/test-downloads-${script}-away)
    set_tests_properties(shell_${name}_away PROPERTIES
      ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1;SASHFOLD_PAGE_PROCESS=1;SASHFOLD_PAGE_PROBE=1")
  endforeach()
  # What extensions do in such a page: their scripts in it and in its frames,
  # their pages in its frames, their rows in its menu, and what they ask of it.
  foreach(script insider scripter frames nested send send-gecko menus additions containers)
    string(REPLACE "-" "_" name ${script})
    add_test(NAME shell_extension_${name}_away
      COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-${script}.script
        --downloads ${CMAKE_BINARY_DIR}/test-downloads-extension-${script}-away)
    set_tests_properties(shell_extension_${name}_away PROPERTIES
      ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1;SASHFOLD_PAGE_PROCESS=1;SASHFOLD_PAGE_PROBE=1")
  endforeach()
  # What the window decides of a site, and the warnings that are its to show.
  add_test(NAME shell_site_engines_away
    COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/site-engines.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
      --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509 --process)
  set_tests_properties(shell_site_engines_away PROPERTIES ENVIRONMENT "SASHFOLD_SITE_ENGINES=1")
  # A frame of another site as a page of its own (the switch is Linux's
  # alone: frames_apart), with its page on a thread of the same process.
  add_test(NAME shell_frame_pages
    COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/frame-pages.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
      --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509 --threads)
  set_tests_properties(shell_frame_pages PROPERTIES ENVIRONMENT "SASHFOLD_SITE_ENGINES=1;SASHFOLD_PAGE_PROCESS=1;SASHFOLD_FRAME_PROCESSES=1")
  # A frame of another site, in that site's process.
  add_test(NAME shell_frame_pages_away
    COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/frame-pages.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
      --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509 --process)
  set_tests_properties(shell_frame_pages_away PROPERTIES ENVIRONMENT "SASHFOLD_SITE_ENGINES=1;SASHFOLD_FRAME_PROCESSES=1")
  # Two windows of two sites, each in a process of its own.
  add_test(NAME shell_window_links_away
    COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/window-links.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
      --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509 --process)
  set_tests_properties(shell_window_links_away PROPERTIES ENVIRONMENT "SASHFOLD_SITE_ENGINES=1")
  foreach(script sites warnings partitions stores referrers capture capture-frames)
    string(REPLACE "-" "_" name ${script})
    add_test(NAME shell_${name}_away
      COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/${script}.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
        --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509 --process)
  endforeach()
  # And windows that pages open.
  foreach(script windows windows-tied)
    string(REPLACE "-" "_" name ${script})
    add_test(NAME shell_${name}_away
      COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/${script}.script
        --downloads ${CMAKE_BINARY_DIR}/test-downloads-${script}-away)
    set_tests_properties(shell_${name}_away PROPERTIES
      ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1;SASHFOLD_PAGE_PROCESS=1;SASHFOLD_PAGE_PROBE=1")
  endforeach()
  add_test(NAME shell_memory_away
    COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/memory.script --js-heap-limit 40
      --downloads ${CMAKE_BINARY_DIR}/test-downloads-memory-away)
  set_tests_properties(shell_memory_away PROPERTIES
    ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1;SASHFOLD_PAGE_PROCESS=1;SASHFOLD_PAGE_PROBE=1")
endif()
add_test(NAME shell_downloads_panel
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/downloads-panel.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_downloads_bar
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/downloads-bar.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_download_bars
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/download-bars.script
    --theme ${CMAKE_CURRENT_SOURCE_DIR}/shell/download-bar-theme.json
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_addons
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/addons.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_runtime
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-runtime.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_worker
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-worker.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_extension_worker PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
add_test(NAME shell_extension_requests
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-requests.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_listeners
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-listeners.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_insider
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-insider.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_scripter
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-scripter.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_frames
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-frames.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_additions
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-additions.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_user_script_worlds
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/user-script-worlds.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_surface
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-surface.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The echo host, registered for this browser, and under another name for
  # other browsers alone.
  set(echo_host "{\"name\":\"com.example.echo\",\"description\":\"a test's host\",\"path\":\"$<TARGET_FILE:native_host_echo>\",\"type\":\"stdio\",\"allowed_origins\":[\"chrome-extension://mlmhbflieljppkfcjlejigmdchcbjbhl/\"]}")
  file(GENERATE OUTPUT ${CMAKE_BINARY_DIR}/test-native-home/.local/share/sashfold/native-messaging-hosts/com.example.echo.json CONTENT "${echo_host}")
  string(REPLACE "com.example.echo" "com.example.elsewhere" elsewhere_host "${echo_host}")
  foreach(folder .config/google-chrome/NativeMessagingHosts .config/chromium/NativeMessagingHosts .mozilla/native-messaging-hosts)
    file(GENERATE OUTPUT ${CMAKE_BINARY_DIR}/test-native-home/${folder}/com.example.elsewhere.json CONTENT "${elsewhere_host}")
  endforeach()
  add_test(NAME shell_extension_native
    COMMAND ${CMAKE_COMMAND} -E env --unset=XDG_CONFIG_HOME --unset=XDG_DATA_HOME HOME=${CMAKE_BINARY_DIR}/test-native-home
      $<TARGET_FILE:sashfold> --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-native.script
      --downloads ${CMAKE_BINARY_DIR}/test-downloads)
endif()
add_test(NAME shell_extension_unseen
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-unseen.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_idle
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-idle.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_permissions
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-permissions.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_import_order
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/import-order.script)
add_test(NAME shell_javascript_links
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/javascript-links.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_keyword
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-keyword.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_nested
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-nested.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_send
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-send.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_send_gecko
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-send-gecko.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_tabs
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-tabs.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads-extension-tabs)
add_test(NAME shell_extension_tabs_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-tabs.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads-extension-tabs-threads)
set_tests_properties(shell_extension_tabs_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
add_test(NAME shell_extension_pressed
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-pressed.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_pressed_threads
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-pressed.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
set_tests_properties(shell_extension_pressed_threads PROPERTIES
  ENVIRONMENT "SASHFOLD_ENGINES=1;SASHFOLD_SCRIPT_THREADS=1")
add_test(NAME shell_extension_menus
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-menus.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_side_panel
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-side-panel.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_button_act
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-button-act.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_sidebar
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-sidebar.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_identity
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-identity.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_containers
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-containers.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_extension_proxy
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/extension-proxy.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_settings
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/settings.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_settings_pages
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/settings-pages.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# Started with a proxy setting of its own, which the settings page then says
# is in use (--proxy direct: no proxy, so nothing here goes anywhere).
add_test(NAME shell_proxy_settings
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/proxy-settings.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads --proxy direct)
# An option only a windowless run reads, with no such run named, opens
# nothing. Were it to, the window would be on a profile of the test's own
# and would close itself at once.
add_test(NAME cli_windowless_option_needs_its_run
  COMMAND sashfold --dump-layout ${CMAKE_CURRENT_SOURCE_DIR}/shell/cookie.html
    --profile ${CMAKE_BINARY_DIR}/test-cli-profile --exit-after 1)
set_tests_properties(cli_windowless_option_needs_its_run PROPERTIES
  PASS_REGULAR_EXPRESSION "--dump-layout goes with --render, --bench or --script")
# A render follows a navigation the page's script asks for, as the window
# does (a challenge handing over to the page it guarded): the page drawn is
# the one navigated to. A move to a fragment of the same page is no new page.
add_test(NAME cli_render_follows_script_navigation
  COMMAND sashfold --render ${CMAKE_CURRENT_SOURCE_DIR}/shell/render-navigate-a.html
    -o ${CMAKE_BINARY_DIR}/test-render-navigate.png --dump-layout)
set_tests_properties(cli_render_follows_script_navigation PROPERTIES
  PASS_REGULAR_EXPRESSION "navigated to [^\n]*render-navigate-b\\.html[^$]*landed"
  FAIL_REGULAR_EXPRESSION "leaving")
add_test(NAME cli_render_stays_on_a_fragment_move
  COMMAND sashfold --render ${CMAKE_CURRENT_SOURCE_DIR}/shell/render-navigate-fragment.html
    -o ${CMAKE_BINARY_DIR}/test-render-fragment.png --dump-layout)
set_tests_properties(cli_render_stays_on_a_fragment_move PROPERTIES
  PASS_REGULAR_EXPRESSION "here"
  FAIL_REGULAR_EXPRESSION "navigated to")
# A render's timers run on a virtual clock and the page's Date moves with it:
# a page that waits two seconds by Date sees them pass inside the budget.
add_test(NAME cli_render_date_moves_with_the_timers
  COMMAND sashfold --render ${CMAKE_CURRENT_SOURCE_DIR}/shell/render-date-moves.html
    -o ${CMAKE_BINARY_DIR}/test-render-date.png --dump-layout)
set_tests_properties(cli_render_date_moves_with_the_timers PROPERTIES
  PASS_REGULAR_EXPRESSION "elapsed"
  FAIL_REGULAR_EXPRESSION "waiting")
# A page's script heap under a ceiling of 40 MB, which the script's page runs into.
add_test(NAME shell_memory
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/memory.script
    --js-heap-limit 40
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# What is held for a page outside its script heap, under the same ceiling.
add_test(NAME shell_memory_held
  COMMAND shell_sites --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/memory-held.script --theme ${CMAKE_SOURCE_DIR}/themes/default.json
    --certificates ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509 --js-heap-limit 40)
# The chrome's words in a proportional face: Sashfold Test Sans, which the
# build writes (the sashfold_test_sans target), handed over by name with the
# machine's own fonts still off.
add_test(NAME shell_typeface
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/typeface.script
    --fonts builtin --add-font ${SASHFOLD_TEST_SANS}
    --theme ${CMAKE_CURRENT_SOURCE_DIR}/shell/typeface-theme.json
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_hidpi
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/hidpi.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
add_test(NAME shell_ime
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/ime.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)
# A page's own copy buttons, the new way and the old.
add_test(NAME shell_copy_buttons
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/copy-buttons.script)
add_test(NAME shell_decorations
  COMMAND sashfold --script ${CMAKE_CURRENT_SOURCE_DIR}/shell/decorations.script
    --downloads ${CMAKE_BINARY_DIR}/test-downloads)

# html5lib conformance: score against the fixtures, hold the committed
# baseline, ratchet it upward as the tokenizer grows.
add_executable(html5lib_tokenizer html5lib_tokenizer.cpp)
target_link_libraries(html5lib_tokenizer PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME html5lib_tokenizer
  COMMAND html5lib_tokenizer
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/html5lib/tokenizer
    ${CMAKE_CURRENT_SOURCE_DIR}/html5lib_tokenizer.baseline)

add_executable(html5lib_tree html5lib_tree.cpp)
target_link_libraries(html5lib_tree PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME html5lib_tree
  COMMAND html5lib_tree
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/html5lib/tree-construction
    ${CMAKE_CURRENT_SOURCE_DIR}/html5lib_tree.baseline)

# Reference tests: rendered pages compared byte-for-byte with committed
# goldens (the renderer is deterministic across OSes and compilers).
add_executable(reftest reftest.cpp)
target_link_libraries(reftest PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME reftest
  COMMAND reftest
    ${CMAKE_CURRENT_SOURCE_DIR}/pages
    ${CMAKE_CURRENT_SOURCE_DIR}/goldens)

# WPT URL conformance, ratcheted like the html5lib suites.
add_executable(wpt_url wpt_url.cpp)
target_link_libraries(wpt_url PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME wpt_url
  COMMAND wpt_url
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/wpt/urltestdata.json
    ${CMAKE_CURRENT_SOURCE_DIR}/wpt_url.baseline)

add_executable(test_inflate test_inflate.cpp)
target_link_libraries(test_inflate PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_inflate
  COMMAND test_inflate ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/inflate)

add_executable(test_brotli test_brotli.cpp)
target_link_libraries(test_brotli PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_brotli
  COMMAND test_brotli ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/brotli)

add_executable(test_woff test_woff.cpp)
target_link_libraries(test_woff PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_woff
  COMMAND test_woff ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fonts)

add_executable(test_http test_http.cpp)
target_link_libraries(test_http PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_http
  COMMAND test_http ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/inflate)

add_executable(test_shaping test_shaping.cpp)
target_link_libraries(test_shaping PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_shaping COMMAND test_shaping ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/shaping)

add_executable(test_truetype test_truetype.cpp)
target_link_libraries(test_truetype PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_truetype
  COMMAND test_truetype ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fonts/SashfoldMono.ttf)

add_executable(test_rasterizer test_rasterizer.cpp)
target_link_libraries(test_rasterizer PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_rasterizer
  COMMAND test_rasterizer ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fonts/SashfoldMono.ttf)

add_executable(test_text_decor test_text_decor.cpp)
target_link_libraries(test_text_decor PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_text_decor COMMAND test_text_decor)

add_executable(test_layout test_layout.cpp)
target_link_libraries(test_layout PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_layout
  COMMAND test_layout ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fonts/SashfoldMono.ttf)

# The Web Platform Tests' reference tests, scored against the checkout
# tools/wpt-fetch.sh makes at wpt/ (a fresh clone has none: fetch it to run
# this one). The baseline names every passing test and only grows.
add_executable(wpt_reftest wpt_reftest.cpp)
target_link_libraries(wpt_reftest PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
if(EXISTS ${CMAKE_SOURCE_DIR}/wpt/css)
  add_test(NAME wpt_reftest
    COMMAND wpt_reftest ${CMAKE_SOURCE_DIR}/wpt
      ${CMAKE_CURRENT_SOURCE_DIR}/wpt/directories.txt
      ${CMAKE_CURRENT_SOURCE_DIR}/wpt/passing.txt
      --revision ${CMAKE_CURRENT_SOURCE_DIR}/wpt/REVISION)
  set_tests_properties(wpt_reftest PROPERTIES TIMEOUT 1800)
endif()

# The suite's testharness.js tests — the scripted ones, scored by subtest —
# from the same checkout (tools/wpt-fetch.sh adds their directories).
add_executable(wpt_testharness wpt_testharness.cpp)
target_link_libraries(wpt_testharness PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
if(EXISTS ${CMAKE_SOURCE_DIR}/wpt/dom)
  add_test(NAME wpt_testharness
    COMMAND wpt_testharness ${CMAKE_SOURCE_DIR}/wpt
      ${CMAKE_CURRENT_SOURCE_DIR}/wpt/harness-directories.txt
      ${CMAKE_CURRENT_SOURCE_DIR}/wpt/harness-passing
      --revision ${CMAKE_CURRENT_SOURCE_DIR}/wpt/REVISION)
  # Its media tests load the GPU video drivers too (lsan-suppressions.txt).
  # It runs many tests at once on threads of its own, and some of them have
  # deadlines in real time: ctest is told, so that `ctest -j` does not start
  # as many other tests beside it as if it were one thread.
  set(wpt_harness_environment "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan-suppressions.txt")
  # Under the address sanitizer the Vulkan driver is left out: the Vulkan
  # loader unloads it when the instance ends, so a leak inside the driver
  # (radv leaks 224 bytes on this machine) is reported from an "unknown
  # module" no suppression can name. The video path is run by the other lanes.
  if(CMAKE_CXX_FLAGS MATCHES "sanitize=address")
    list(APPEND wpt_harness_environment "VK_DRIVER_FILES=/nonexistent.json" "VK_ICD_FILENAMES=/nonexistent.json")
  endif()
  set_tests_properties(wpt_testharness PROPERTIES TIMEOUT 1800 PROCESSORS 4
    ENVIRONMENT "${wpt_harness_environment}")
endif()

# test262, the ECMAScript conformance suite, scored against the checkout
# tools/test262-fetch.sh makes at test262/ (a fresh clone has none). The
# baseline names every passing test and only grows.
add_executable(test262_runner test262_runner.cpp)
target_link_libraries(test262_runner PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
if(EXISTS ${CMAKE_SOURCE_DIR}/test262/harness)
  add_test(NAME test262
    COMMAND test262_runner ${CMAKE_SOURCE_DIR}/test262
      ${CMAKE_CURRENT_SOURCE_DIR}/test262/directories.txt
      ${CMAKE_CURRENT_SOURCE_DIR}/test262/passing.txt
      --revision ${CMAKE_CURRENT_SOURCE_DIR}/test262/REVISION)
  set_tests_properties(test262 PROPERTIES TIMEOUT 3600)
endif()
add_executable(test_x509 test_x509.cpp)
target_link_libraries(test_x509 PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_x509 COMMAND test_x509 ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509)
add_executable(test_validate test_validate.cpp)
target_link_libraries(test_validate PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_validate COMMAND test_validate ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/x509)

# The certificate warning page and the exceptions made from it.
add_executable(test_certificate_warning test_certificate_warning.cpp)
target_link_libraries(test_certificate_warning PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_certificate_warning COMMAND test_certificate_warning)

# A whole TLS 1.3 handshake against the openssl command's own server on the
# loopback interface, when the configure step finds an openssl: a development
# tool, never linked, and the test SKIPs its live half without one. The
# crafted retry-request cases in the same file run everywhere.
add_executable(test_tls_handshake test_tls_handshake.cpp)
target_link_libraries(test_tls_handshake PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
find_program(SASHFOLD_OPENSSL openssl)
if(SASHFOLD_OPENSSL)
  add_test(NAME test_tls_handshake COMMAND test_tls_handshake ${SASHFOLD_OPENSSL})
else()
  add_test(NAME test_tls_handshake COMMAND test_tls_handshake)
endif()
set_tests_properties(test_tls_handshake PROPERTIES TIMEOUT 300)

# HTTP/2 and HPACK, then fetches against a loopback HTTP/2 server the test
# writes itself; the one check through TLS runs against node's own HTTP/2
# server (with a certificate openssl makes) when the configure step finds
# both, and SKIPs without them.
add_executable(test_http2 test_http2.cpp)
target_link_libraries(test_http2 PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
find_program(SASHFOLD_NODE node)
if(SASHFOLD_OPENSSL AND SASHFOLD_NODE)
  add_test(NAME test_http2 COMMAND test_http2 ${SASHFOLD_OPENSSL} ${SASHFOLD_NODE})
else()
  add_test(NAME test_http2 COMMAND test_http2)
endif()
set_tests_properties(test_http2 PROPERTIES TIMEOUT 180)

add_executable(test_pdf_scripts test_pdf_scripts.cpp)
target_link_libraries(test_pdf_scripts PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_test(NAME test_pdf_scripts
  COMMAND test_pdf_scripts ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/pdf)
add_executable(test_pdf test_pdf.cpp)
target_link_libraries(test_pdf PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
add_dependencies(test_pdf sashfold_test_sans)
add_test(NAME test_pdf
  COMMAND test_pdf ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/pdf ${SASHFOLD_TEST_SANS})

# ITU-T H.264.1's conformance bitstreams through the software decoder,
# against the checkout tools/h264-conformance-fetch.sh makes at
# h264-conformance/ (a fresh clone has none: fetch it to run this one).
add_executable(h264_conformance h264_conformance.cpp)
target_link_libraries(h264_conformance PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
if(EXISTS ${CMAKE_SOURCE_DIR}/h264-conformance)
  add_test(NAME h264_conformance
    COMMAND h264_conformance ${CMAKE_SOURCE_DIR}/h264-conformance ${CMAKE_CURRENT_SOURCE_DIR}/h264-conformance/streams.txt)
  set_tests_properties(h264_conformance PROPERTIES TIMEOUT 600)
  # The same streams the way <video> decodes them: the best decoder there
  # is, with its fallbacks and the drivers' known faults routed around.
  add_test(NAME h264_conformance_playback
    COMMAND h264_conformance ${CMAKE_SOURCE_DIR}/h264-conformance ${CMAKE_CURRENT_SOURCE_DIR}/h264-conformance/streams.txt --api playback)
  set_tests_properties(h264_conformance_playback PROPERTIES TIMEOUT 900)
endif()

# The WebM project's VP9 test vectors through the software decoder, against
# the MD5 of every frame they show, from the checkout
# tools/vp9-conformance-fetch.sh makes at vp9-conformance/ (a fresh clone
# has none: fetch it to run this one).
add_executable(vp9_conformance vp9_conformance.cpp)
target_link_libraries(vp9_conformance PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
if(EXISTS ${CMAKE_SOURCE_DIR}/vp9-conformance)
  add_test(NAME vp9_conformance
    COMMAND vp9_conformance ${CMAKE_SOURCE_DIR}/vp9-conformance ${CMAKE_CURRENT_SOURCE_DIR}/vp9-conformance/streams.txt)
  set_tests_properties(vp9_conformance PROPERTIES TIMEOUT 600)
endif()

# ISO/IEC 14496-26's HE-AAC (SBR) conformance streams against their
# reference outputs, every one at 100 dB or better, from sbr-conformance/
# (ISO's files, never in the repository: tools/sbr-conformance.sh fetches
# them into a folder given; a fresh clone has none, and skips this one).
if(EXISTS ${CMAKE_SOURCE_DIR}/sbr-conformance)
  add_test(NAME sbr_conformance
    COMMAND bash ${CMAKE_SOURCE_DIR}/tools/sbr-conformance.sh $<TARGET_FILE:media_probe> ${CMAKE_SOURCE_DIR}/sbr-conformance)
  set_tests_properties(sbr_conformance PROPERTIES TIMEOUT 900)
endif()

# No test can make a sound: every test run by ctest is told of a sound
# server that is not there, so one that reaches for the machine's speakers
# (instead of the silent device its page should have been given) finds none.
# Kept last, so that it covers every test above.
get_property(sashfold_all_tests DIRECTORY PROPERTY TESTS)
foreach(sashfold_one_test IN LISTS sashfold_all_tests)
  set_property(TEST ${sashfold_one_test} APPEND PROPERTY ENVIRONMENT "PULSE_SERVER=unix:/nonexistent/sashfold-tests")
endforeach()

# The WebAssembly specification's test suite: the scripts' text format read
# by a parser of our own (tests/wasm/, a test tool only), run on the engine,
# scored against the checkout tools/wasm-testsuite-fetch.sh makes.
add_library(sashfold_wast STATIC wasm/Wast.cpp wasm/WastLexer.cpp wasm/WastModule.cpp wasm/WastOps.cpp)
target_link_libraries(sashfold_wast PRIVATE sashfold_warnings)
add_executable(wasm_spec wasm_spec.cpp)
target_link_libraries(wasm_spec PRIVATE sashfold_core sashfold_wast sashfold_warnings sashfold_test_support)
if(EXISTS ${CMAKE_SOURCE_DIR}/wasm-testsuite/i32.wast)
  add_test(NAME wasm_spec
    COMMAND wasm_spec ${CMAKE_SOURCE_DIR}/wasm-testsuite
      ${CMAKE_CURRENT_SOURCE_DIR}/wasm-spec/files.txt
      ${CMAKE_CURRENT_SOURCE_DIR}/wasm-spec/passing.txt)
  # Strict: the compiled tier aborts where its slot heights and the
  # validator's disagree, rather than declining the function.
  set_tests_properties(wasm_spec PROPERTIES TIMEOUT 900 ENVIRONMENT SASHFOLD_WASM_JIT_STRICT=1)
endif()
# The compiled tier's own cases (calls, recursion past its machine-stack
# budget, an interrupt deep in compiled calls), every assertion required,
# under each tier.
# interrupt.wast alone has a short deadline (the rest may take seconds
# interpreted on a slow machine).
foreach(tier jit interp)
  add_test(NAME wasm_jit_${tier}
    COMMAND wasm_spec ${CMAKE_CURRENT_SOURCE_DIR}/wasm-jit
      ${CMAKE_CURRENT_SOURCE_DIR}/wasm-jit/files.txt
      ${CMAKE_CURRENT_SOURCE_DIR}/wasm-jit/passing.txt --strict)
  add_test(NAME wasm_jit_interrupt_${tier}
    COMMAND wasm_spec ${CMAKE_CURRENT_SOURCE_DIR}/wasm-jit
      ${CMAKE_CURRENT_SOURCE_DIR}/wasm-jit/interrupt.txt
      ${CMAKE_CURRENT_SOURCE_DIR}/wasm-jit/passing.txt --strict --deadline 1)
  set_tests_properties(wasm_jit_${tier} wasm_jit_interrupt_${tier} PROPERTIES TIMEOUT 300
    ENVIRONMENT "SASHFOLD_WASM_TIER=${tier};SASHFOLD_WASM_JIT_STRICT=1")
endforeach()

# WebGL: the GL state driven with no script, its pictures read back from
# whatever Vulkan device the machine has and held to values worked out by
# hand (SASHFOLD_REQUIRE_GPU=1 makes having no device a failure).
sashfold_test(test_webgl)
# WebGL as a page's script has it: contexts, the interfaces, drawing read
# back, the canvas's picture, textures of the page's pictures, extensions,
# and a context lost and restored.
sashfold_test(test_webgl_page)

# The Khronos WebGL conformance suite (github.com/KhronosGroup/WebGL), scored
# by assertion against a baseline that only grows. The checkout is not in
# the tree: point SASHFOLD_WEBGL_SUITE at one (the default is webgl-conformance/
# at the repository root). The suite is long, so it runs as shards, each
# its own test.
add_executable(webgl_conformance webgl_conformance.cpp)
target_link_libraries(webgl_conformance PRIVATE sashfold_core sashfold_warnings sashfold_test_support)
set(SASHFOLD_WEBGL_SUITE "${CMAKE_SOURCE_DIR}/webgl-conformance" CACHE PATH "A checkout of the Khronos WebGL conformance suite")
if(EXISTS ${SASHFOLD_WEBGL_SUITE}/sdk/tests/conformance/00_test_list.txt)
  foreach(shard RANGE 0 5)
    add_test(NAME webgl_conformance_1_${shard}
      COMMAND webgl_conformance ${SASHFOLD_WEBGL_SUITE} ${CMAKE_CURRENT_SOURCE_DIR}/webgl/passing.txt
        --suite conformance --shard ${shard}/6)
    set_tests_properties(webgl_conformance_1_${shard} PROPERTIES TIMEOUT 900 PROCESSORS 4)
  endforeach()
endif()
# What WebGL 2 adds, driven the same way as test_webgl.
sashfold_test(test_webgl2)
