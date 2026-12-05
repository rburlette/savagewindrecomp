# PC VR build rules (included from Makefile after RTFLAGS/CXXFLAGS are initialized).
.DEFAULT_GOAL := all

RT_HDRS  += $(wildcard runtime/hle/*.h) $(wildcard runtime/xr/*.h) $(wildcard runtime/services/*.h)
$(B)/rt/nvn/vulkan/exec.o: $(wildcard runtime/nvn/vulkan/vr_exec_*.inc)
$(B)/rt/nvn/vulkan/device.o: $(wildcard runtime/nvn/vulkan/vr_device_hooks.inc)
$(B)/rt/nvn/vulkan/shaders.o: $(wildcard runtime/nvn/vulkan/vr_shaders_hooks.inc)
$(B)/rt/nvn/vulkan/textures.o: $(wildcard runtime/nvn/vulkan/vr_textures_eye_scale.inc)
$(B)/rt/nvn/vulkan/dlss.o: $(wildcard runtime/nvn/vulkan/vr_dlss_eye.inc)
$(B)/rt/settings.o: $(wildcard runtime/pc_vr_settings.inc)
$(B)/rt/dispatch.o: $(wildcard runtime/pc_vr_control_commands.inc)
$(B)/rt/platform/windows.o: $(wildcard runtime/platform/pc_vr_data_watch_windows.inc)
# Full runtime builds enable PC VR hooks; upstream standalone unit-test targets omit RTFLAGS/CXXFLAGS and take
# static inline no-op stubs from runtime/pc_vr.h automatically.
RTFLAGS  += -DSAVAGEWIND_PC_VR=1
CXXFLAGS += -DSAVAGEWIND_PC_VR=1

# Separate shader-id header for PC VR shader patches so upstream's SHADER_IDS rule stays untouched.
VR_FIELD_CLOUD_ID := $(shell cat runtime/nvn/vulkan/vr_field_cloud_shader.h | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)
VR_RADIAL_DEPTH_ID := $(shell cat runtime/nvn/vulkan/vr_radial_depth_shader.h | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)
VR_RAIN_SPLASH_ID := $(shell cat runtime/nvn/vulkan/vr_rain_splash_shader.h | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)
VR_WATER_NORMAL_ID := $(shell cat runtime/nvn/vulkan/vr_water_normal_shader.h | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)
VR_SHADER_IDS := $(B)/inc/vr_shader_ids.h
$(shell mkdir -p $(B)/inc && printf '#define VR_FIELD_CLOUD_SHADER_ID "%s"\n#define VR_RADIAL_DEPTH_SHADER_ID "%s"\n#define VR_RAIN_SPLASH_SHADER_ID "%s"\n#define VR_WATER_NORMAL_SHADER_ID "%s"\n' '$(VR_FIELD_CLOUD_ID)' '$(VR_RADIAL_DEPTH_ID)' '$(VR_RAIN_SPLASH_ID)' '$(VR_WATER_NORMAL_ID)' > $(VR_SHADER_IDS).new && \
        if [ "$$(cat $(VR_SHADER_IDS) 2>/dev/null)" = "$$(cat $(VR_SHADER_IDS).new)" ]; then rm -f $(VR_SHADER_IDS).new; else mv -f $(VR_SHADER_IDS).new $(VR_SHADER_IDS); fi)
$(B)/rt/nvn/vulkan/shaders.o: $(VR_SHADER_IDS)
$(B)/rt/nvn/vulkan/shaders.o: RTFLAGS += -include $(VR_SHADER_IDS)

# PC VR: the stall sampler guards its stack walks with SEH (__try).
$(B)/rt/pc_vr_stall_sampler.o: RTFLAGS += -fms-extensions

# Explicit OpenXR build variant; use a separate B directory so desktop objects cannot be reused with different flags.
ifeq ($(OPENXR),1)
ifeq ($(PLATFORM),macos)
$(error OPENXR=1 is currently supported on Windows and Linux)
endif
ifeq ($(strip $(OPENXR_CFLAGS)),)
$(error OPENXR=1 requires OPENXR_CFLAGS pointing to official Khronos headers)
endif
ifeq ($(strip $(OPENXR_LIBS)),)
$(error OPENXR=1 requires OPENXR_LIBS for the official Khronos loader)
endif
RTFLAGS  += -DSAVAGEWIND_WITH_OPENXR=1 $(OPENXR_CFLAGS)
CXXFLAGS += -DSAVAGEWIND_WITH_OPENXR=1 $(OPENXR_CFLAGS)
LDFLAGS  += $(OPENXR_LIBS)
endif

# PROFILE_PDB=1 (Windows): CodeView debug information and a PDB beside the executable for Windows profilers.
ifeq ($(PROFILE_PDB),1)
RTFLAGS  += -gcodeview
CXXFLAGS += -gcodeview
LDFLAGS  += -Wl,--pdb=$(B)/savagewind.pdb
endif
