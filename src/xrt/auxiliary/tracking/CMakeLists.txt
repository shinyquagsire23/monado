# Copyright 2019-2022, Collabora, Ltd.
# SPDX-License-Identifier: BSL-1.0

xrt_optimized_math_flags()

add_library(
	aux_tracking STATIC
	t_camera_models.cpp
	t_camera_models.h
	t_camera_models.hpp
	t_data_utils.c
	t_dead_reckoning.h
	t_dead_reckoning.c
	t_imu_fusion.hpp
	t_imu.cpp
	t_imu.h
	t_openvr_tracker.cpp
	t_openvr_tracker.h
	t_tracking.h
	)
target_link_libraries(
	aux_tracking
	PUBLIC aux-includes xrt-external-cjson
	PRIVATE
		aux_math
		aux_util
		xrt-external-flexkalman
		xrt-external-hungarian
		xrt-optimized-math
	)

if(XRT_HAVE_OPENCV)
	target_sources(
		aux_tracking
		PRIVATE
			t_calibration_opencv.hpp
			t_calibration.cpp
			t_convert.cpp
			t_file.cpp
			t_frame_cv_mat_wrapper.cpp
			t_frame_cv_mat_wrapper.hpp
			t_fusion.hpp
			t_helper_debug_sink.hpp
			t_hsv_filter.c
			t_kalman.cpp
		)
	if(NOT APPLE)
		target_sources(
			aux_tracking
			PRIVATE
				t_debug_hsv_filter.cpp
				t_debug_hsv_picker.cpp
				t_debug_hsv_viewer.cpp
			)
	endif()
	if(XRT_BUILD_DRIVER_PSMV)
		target_sources(aux_tracking PRIVATE t_tracker_psmv_fusion.hpp t_tracker_psmv.cpp)
	endif()
	if(XRT_BUILD_DRIVER_PSVR)
		target_sources(aux_tracking PRIVATE t_tracker_psvr.cpp)
	endif()
	target_include_directories(aux_tracking SYSTEM PRIVATE ${OpenCV_INCLUDE_DIRS})
	target_link_libraries(aux_tracking PUBLIC ${OpenCV_LIBRARIES})
endif()

target_link_libraries(aux_tracking PRIVATE aux_util_sink)

if(ANDROID)
	target_compile_options(aux_tracking PRIVATE -Wno-gnu-offsetof-extensions)
endif()

# t_euroc_recorder needs a Windows implementation of os_realtime_get_ns.
if(NOT WIN32)
	target_sources(aux_tracking PRIVATE t_euroc_recorder.cpp t_euroc_recorder.h)
endif()

if(XRT_FEATURE_SLAM)
	target_sources(aux_tracking PRIVATE t_vit_loader.c t_tracker_slam.cpp)
	target_link_libraries(aux_tracking PRIVATE xrt-external-vit ${CMAKE_DL_LIBS})
endif()

if(XRT_HAVE_OPENVR)
	target_link_libraries(aux_tracking PRIVATE xrt-external-openvr ${OPENVR_LIBRARIES})
endif()
