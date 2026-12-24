# Builds the portable face code on this computer, for tests and pictures.
# Nothing here is part of the firmware.
#
#   make test    build and run the tests
#   make sheet   render every expression into one PNG in $(OUT)
#   make all     both

OUT ?= /tmp/opencode/esp/face-host
CORE := ../../components/face_core/face_core.c
RENDER := ../../components/face_render/face_render.c
PROTO := ../../components/face_proto/face_proto.c
TEXT := ../../components/face_text/face_text.c
HUD := ../../components/face_hud/face_hud.c ../../components/face_hud/face_hud_page.c
GIF := ../../components/face_gif/face_gif.c
PACK := ../../components/face_pack/face_pack.c
VOICE := ../../components/face_voice/face_voice.c
VISION := ../../components/face_vision/face_vision.c
AGENT := ../../components/face_agent/face_agent.c
PROMPT := ../../components/face_prompt/face_prompt.c
WIDGET := ../../components/face_widget/face_widget.c
MIND := ../../components/face_mind/face_mind.c
CANVAS := ../../components/face_canvas/face_canvas.c
SYNTH := ../../components/face_synth/face_synth.c
SENSE := ../../components/face_sense/face_sense.c
WORLD := ../../components/face_world/face_world.c
RUVIEW := ../../components/face_ruview/face_ruview.c
LAUNCHER := ../../components/face_launcher/face_launcher.c
CORE_H := ../../components/face_core/include/face_core.h
RENDER_H := ../../components/face_render/include/face_render.h
PROTO_H := ../../components/face_proto/include/face_proto.h
TEXT_H := ../../components/face_text/include/face_text.h
HUD_H := ../../components/face_hud/include/face_hud.h
GIF_H := ../../components/face_gif/include/face_gif.h
PACK_H := ../../components/face_pack/include/face_pack.h
VOICE_H := ../../components/face_voice/include/face_voice.h
VISION_H := ../../components/face_vision/include/face_vision.h
AGENT_H := ../../components/face_agent/include/face_agent.h
PROMPT_H := ../../components/face_prompt/include/face_prompt.h
WIDGET_H := ../../components/face_widget/include/face_widget.h
MIND_H := ../../components/face_mind/include/face_mind.h
CANVAS_H := ../../components/face_canvas/include/face_canvas.h
SYNTH_H := ../../components/face_synth/include/face_synth.h
SENSE_H := ../../components/face_sense/include/face_sense.h
WORLD_H := ../../components/face_world/include/face_world.h
RUVIEW_H := ../../components/face_ruview/include/face_ruview.h
LAUNCHER_H := ../../components/face_launcher/include/face_launcher.h
INC := -I../../components/face_core/include -I../../components/face_render/include -I../../components/face_proto/include -I../../components/face_text/include -I../../components/face_hud/include -I../../components/face_gif/include -I../../components/face_pack/include -I../../components/face_voice/include -I../../components/face_vision/include -I../../components/face_agent/include -I../../components/face_prompt/include -I../../components/face_widget/include -I../../components/face_mind/include -I../../components/face_canvas/include -I../../components/face_synth/include -I../../components/face_sense/include -I../../components/face_world/include -I../../components/face_ruview/include -I../../components/face_launcher/include
CFLAGS ?= -O2 -std=c99 -Wall -Wextra -Werror
CC ?= gcc
LDLIBS := -lm

.PHONY: all test sheet clean

all: $(OUT)/face_test $(OUT)/test_m23_m24 $(OUT)/test_m25_m27 $(OUT)/test_ruview $(OUT)/test_launcher $(OUT)/face_sheet $(OUT)/render_one $(OUT)/replay

$(OUT):
	mkdir -p $(OUT)

$(OUT)/replay: replay.c png_writer.c $(CORE) $(RENDER) $(CORE_H) $(RENDER_H) png_writer.h | $(OUT)
	$(CC) $(CFLAGS) $(INC) -o $@ replay.c png_writer.c $(CORE) $(RENDER) $(LDLIBS)

$(OUT)/render_one: render_one.c png_writer.c $(CORE) $(RENDER) $(CORE_H) $(RENDER_H) png_writer.h | $(OUT)
	$(CC) $(CFLAGS) $(INC) -o $@ render_one.c png_writer.c $(CORE) $(RENDER) $(LDLIBS)

one: $(OUT)/render_one
	$(OUT)/render_one $(NAME) $(WIDTH) $(HEIGHT) $(OUT)/one-$(NAME).png

$(OUT)/face_test: test_face.c png_writer.c $(CORE) $(RENDER) $(PROTO) $(TEXT) $(HUD) $(GIF) $(PACK) $(VOICE) $(VISION) $(AGENT) $(PROMPT) $(WIDGET) $(CORE_H) $(RENDER_H) $(PROTO_H) $(TEXT_H) $(HUD_H) $(GIF_H) $(PACK_H) $(VOICE_H) $(VISION_H) $(AGENT_H) $(PROMPT_H) $(WIDGET_H) png_writer.h | $(OUT)
	$(CC) $(CFLAGS) $(INC) -o $@ test_face.c png_writer.c $(CORE) $(RENDER) $(PROTO) $(TEXT) $(HUD) $(GIF) $(PACK) $(VOICE) $(VISION) $(AGENT) $(PROMPT) $(WIDGET) $(LDLIBS)

$(OUT)/test_m23_m24: test_m23_m24.c $(TEXT) $(MIND) $(CANVAS) $(TEXT_H) $(MIND_H) $(CANVAS_H) | $(OUT)
	$(CC) $(CFLAGS) $(INC) -o $@ test_m23_m24.c $(TEXT) $(MIND) $(CANVAS) $(LDLIBS)

$(OUT)/test_m25_m27: test_m25_m27.c $(TEXT) $(SYNTH) $(SENSE) $(VISION) $(WORLD) $(TEXT_H) $(SYNTH_H) $(SENSE_H) $(VISION_H) $(WORLD_H) | $(OUT)
	$(CC) $(CFLAGS) $(INC) -o $@ test_m25_m27.c $(TEXT) $(SYNTH) $(SENSE) $(VISION) $(WORLD) $(LDLIBS)

$(OUT)/test_ruview: test_ruview.c $(TEXT) $(RUVIEW) $(TEXT_H) $(RUVIEW_H) | $(OUT)
	$(CC) $(CFLAGS) $(INC) -o $@ test_ruview.c $(TEXT) $(RUVIEW) $(LDLIBS)

$(OUT)/test_launcher: test_launcher.c $(TEXT) $(HUD) $(LAUNCHER) $(TEXT_H) $(HUD_H) $(LAUNCHER_H) | $(OUT)
	$(CC) $(CFLAGS) $(INC) -o $@ test_launcher.c $(TEXT) $(HUD) $(LAUNCHER) $(LDLIBS)

$(OUT)/face_sheet: render_sheet.c png_writer.c $(CORE) $(RENDER) $(CORE_H) $(RENDER_H) png_writer.h | $(OUT)
	$(CC) $(CFLAGS) $(INC) -o $@ render_sheet.c png_writer.c $(CORE) $(RENDER) $(LDLIBS)

test: $(OUT)/face_test $(OUT)/test_m23_m24 $(OUT)/test_m25_m27 $(OUT)/test_ruview $(OUT)/test_launcher
	$(OUT)/face_test
	$(OUT)/test_m23_m24
	$(OUT)/test_m25_m27
	$(OUT)/test_ruview
	$(OUT)/test_launcher

sheet: $(OUT)/face_sheet
	$(OUT)/face_sheet $(OUT)/face-sheet.png

clean:
	rm -f $(OUT)/face_test $(OUT)/test_m23_m24 $(OUT)/test_m25_m27 $(OUT)/test_ruview $(OUT)/test_launcher $(OUT)/face_sheet $(OUT)/render_one $(OUT)/replay

ifneq ($(filter clean,$(MAKECMDGOALS)),)
$(OUT)/face_test $(OUT)/test_m23_m24 $(OUT)/test_m25_m27 $(OUT)/test_ruview $(OUT)/test_launcher $(OUT)/face_sheet $(OUT)/render_one $(OUT)/replay: clean
endif
