CXX       ?= g++
GLSLANG   ?= glslangValidator
PYTHON    ?= python3

ROOT      := $(abspath ..)
LINUX_DIR := $(abspath .)
FFX_SDK   := $(LINUX_DIR)/third_party/fidelityfx-vk/sdk

BUILD_DIR := $(LINUX_DIR)/build
GEN_DIR   := $(BUILD_DIR)/generated
FFX_SHD   := $(BUILD_DIR)/ffx_shaders
OBJ_DIR   := $(BUILD_DIR)/obj
DIST_DIR  := $(LINUX_DIR)/dist

TARGET_SO := $(DIST_DIR)/libopenmw_dlss_fsr.so
TEST_BIN  := $(BUILD_DIR)/test_linux_upscaler

COMMON_FLAGS := -std=c++20 -O2 -fPIC -fvisibility=hidden -fvisibility-inlines-hidden
OUR_CXXFLAGS := $(COMMON_FLAGS) -Wall -Wextra -Werror \
    -I$(LINUX_DIR)/src -I$(BUILD_DIR) -I$(ROOT)/shared -I$(ROOT)/src \
    -isystem $(FFX_SDK)/include

FFX_CXXFLAGS := $(COMMON_FLAGS) -w \
    -include $(LINUX_DIR)/src/ffx_linux_compat.hpp \
    -DFFX_GCC=1 -DFFX_FSR3UPSCALER=1 -DFFX_OF=1 -DFFX_FI=1 \
    -I$(FFX_SDK)/include -I$(FFX_SDK)/src/shared \
    -I$(FFX_SDK)/src/backends/shared -I$(FFX_SDK)/src/components \
    -I$(FFX_SHD)

FFX_SRCS := \
    $(FFX_SDK)/src/shared/ffx_assert.cpp \
    $(FFX_SDK)/src/shared/ffx_message.cpp \
    $(FFX_SDK)/src/shared/ffx_object_management.cpp \
    $(FFX_SDK)/src/shared/ffx_breadcrumbs_list.cpp \
    $(FFX_SDK)/src/backends/shared/ffx_shader_blobs.cpp \
    $(FFX_SDK)/src/backends/shared/blob_accessors/ffx_fsr3upscaler_shaderblobs.cpp \
    $(FFX_SDK)/src/backends/shared/blob_accessors/ffx_opticalflow_shaderblobs.cpp \
    $(FFX_SDK)/src/backends/shared/blob_accessors/ffx_frameinterpolation_shaderblobs.cpp \
    $(FFX_SDK)/src/backends/vk/ffx_vk.cpp \
    $(FFX_SDK)/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp \
    $(FFX_SDK)/src/components/opticalflow/ffx_opticalflow.cpp \
    $(FFX_SDK)/src/components/frameinterpolation/ffx_frameinterpolation.cpp

OUR_SRCS := \
    $(LINUX_DIR)/src/linux_log.cpp \
    $(LINUX_DIR)/src/ngx_vk_loader.cpp \
    $(LINUX_DIR)/src/vk_upscaler.cpp \
    $(LINUX_DIR)/src/gl_preload.cpp

FFX_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/ffx_%.o,$(notdir $(FFX_SRCS)))
OUR_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/our_%.o,$(notdir $(OUR_SRCS)))

SPV_HDRS := \
    $(GEN_DIR)/up_post_comp_spv.hpp \
    $(GEN_DIR)/fsr_reactive_comp_spv.hpp \
    $(GEN_DIR)/composite_vert_spv.hpp \
    $(GEN_DIR)/composite_frag_spv.hpp \
    $(GEN_DIR)/fg_ui_overlay_frag_spv.hpp

FFX_STAMP := $(FFX_SHD)/.ffx_shaders_v114.ok

.PHONY: all test dist clean

all: dist test

$(BUILD_DIR) $(GEN_DIR) $(FFX_SHD) $(OBJ_DIR) $(DIST_DIR)/shaders:
	@mkdir -p $@

$(FFX_STAMP): $(LINUX_DIR)/tools/compile_ffx_shaders.py | $(FFX_SHD)
	$(PYTHON) $(LINUX_DIR)/tools/compile_ffx_shaders.py "$(FFX_SDK)" "$(FFX_SHD)"

$(GEN_DIR)/up_post_comp_spv.hpp: $(LINUX_DIR)/shaders/up_post.comp | $(GEN_DIR)
	$(GLSLANG) -V --vn kUpPostCompSpv $< -o $@

$(GEN_DIR)/fsr_reactive_comp_spv.hpp: $(LINUX_DIR)/shaders/fsr_reactive.comp | $(GEN_DIR)
	$(GLSLANG) -V --vn kFsrReactiveCompSpv $< -o $@

$(GEN_DIR)/composite_vert_spv.hpp: $(LINUX_DIR)/shaders/composite.vert | $(GEN_DIR)
	$(GLSLANG) -V --vn kCompositeVertSpv $< -o $@

$(GEN_DIR)/composite_frag_spv.hpp: $(LINUX_DIR)/shaders/composite.frag | $(GEN_DIR)
	$(GLSLANG) -V --vn kCompositeFragSpv $< -o $@

$(GEN_DIR)/fg_ui_overlay_frag_spv.hpp: $(LINUX_DIR)/shaders/fg_ui_overlay.frag | $(GEN_DIR)
	$(GLSLANG) -V --vn kFgUiOverlayFragSpv $< -o $@

vpath %.cpp $(FFX_SDK)/src/shared $(FFX_SDK)/src/backends/shared $(FFX_SDK)/src/backends/shared/blob_accessors $(FFX_SDK)/src/backends/vk $(FFX_SDK)/src/components/fsr3upscaler $(FFX_SDK)/src/components/opticalflow $(FFX_SDK)/src/components/frameinterpolation $(LINUX_DIR)/src

$(OBJ_DIR)/ffx_%.o: %.cpp $(FFX_STAMP) | $(OBJ_DIR)
	$(CXX) $(FFX_CXXFLAGS) -c $< -o $@

$(OBJ_DIR)/our_%.o: %.cpp $(SPV_HDRS) | $(OBJ_DIR)
	$(CXX) $(OUR_CXXFLAGS) -c $< -o $@

$(TARGET_SO): $(OUR_OBJS) $(FFX_OBJS) $(LINUX_DIR)/exports.map | $(DIST_DIR)/shaders
	$(CXX) -shared -o $@ $(OUR_OBJS) $(FFX_OBJS) \
		-lvulkan -ldl -pthread \
		-Wl,--version-script=$(LINUX_DIR)/exports.map \
		-Wl,--exclude-libs,ALL \
		-Wl,--no-undefined

dist: $(TARGET_SO) | $(DIST_DIR)/shaders
	cp -f "$(ROOT)/shaders/omw_dlss_fsr.omwfx" "$(DIST_DIR)/shaders/omw_dlss_fsr.omwfx"
	cp -f "$(LINUX_DIR)/run_openmw_dlss_fsr.sh" "$(DIST_DIR)/run_openmw_dlss_fsr.sh"
	chmod 755 "$(DIST_DIR)/run_openmw_dlss_fsr.sh"

test: $(TEST_BIN)

$(TEST_BIN): $(LINUX_DIR)/tests/test_linux_upscaler.cpp | $(BUILD_DIR)
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Werror $< -o $@ -lEGL -lGL -ldl

clean:
	rm -rf "$(BUILD_DIR)" "$(DIST_DIR)"
