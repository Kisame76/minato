# The UI's sounds in the guest's /system/media/audio/ui, which runtime/bionic/CMakeLists.txt includes beside the fonts,
# so that <build>/system is put together in one place: MediaActionSound's camera and video sounds and the sound effects
# of AudioManager, each under the name AOSP's data/sounds/AllAudio.mk installs it with (aosp_product.mk and
# full_base.mk inherit it). Copied at build time, each again when its source changes. A sound this list lacks stays
# silent, with Android's log line for a file that is not there. The sounds are in the sources list's default set.
set(guest_sound_sources
  frameworks_base_sounds/data/sounds/effects/ogg/camera_click_48k.ogg=camera_click.ogg
  frameworks_base_sounds/data/sounds/effects/ogg/camera_focus.ogg
  frameworks_base_sounds/data/sounds/effects/ogg/VideoRecord_48k.ogg=VideoRecord.ogg
  frameworks_base_sounds/data/sounds/effects/ogg/VideoStop_48k.ogg=VideoStop.ogg
  frameworks_base_sounds/data/sounds/effects/ogg/Effect_Tick_48k.ogg=Effect_Tick.ogg
  frameworks_base_sounds/data/sounds/effects/ogg/KeypressStandard_120_48k.ogg=KeypressStandard.ogg
  frameworks_base_sounds/data/sounds/effects/ogg/KeypressSpacebar_120_48k.ogg=KeypressSpacebar.ogg
  frameworks_base_sounds/data/sounds/effects/ogg/KeypressDelete_120_48k.ogg=KeypressDelete.ogg
  frameworks_base_sounds/data/sounds/effects/ogg/KeypressReturn_120_48k.ogg=KeypressReturn.ogg
  frameworks_base_sounds/data/sounds/effects/ogg/KeypressInvalid_120_48k.ogg=KeypressInvalid.ogg)
set(guest_sounds)
foreach(entry IN LISTS guest_sound_sources)
  # "<source>=<name>" installs the source under another name.
  string(REPLACE "=" ";" parts "${entry}")
  list(GET parts 0 sound)
  if(NOT EXISTS "${APK_SOURCES}/${sound}")
    message(FATAL_ERROR "${APK_SOURCES}/${sound} is missing: run tools/fetch-sources.py")
  endif()
  get_filename_component(name "${sound}" NAME)
  list(LENGTH parts parts_length)
  if(parts_length EQUAL 2)
    list(GET parts 1 name)
  endif()
  add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/system/media/audio/ui/${name}"
    COMMAND ${CMAKE_COMMAND} -E copy "${APK_SOURCES}/${sound}" "${CMAKE_BINARY_DIR}/system/media/audio/ui/${name}"
    DEPENDS "${APK_SOURCES}/${sound}" VERBATIM)
  list(APPEND guest_sounds "${CMAKE_BINARY_DIR}/system/media/audio/ui/${name}")
endforeach()
add_custom_target(guest_sounds ALL DEPENDS ${guest_sounds})
