PKGS = libpipewire-0.3 rubberband rnnoise
CXXFLAGS ?= -O2 -march=native
greyvox-engine: engine.cpp
	$(CXX) -std=c++20 $(CXXFLAGS) -ffast-math -fno-finite-math-only -Wall -Wno-missing-field-initializers $$(pkg-config --cflags $(PKGS)) $< -o $@ $$(pkg-config --libs $(PKGS))
clean:
	rm -f greyvox-engine
.PHONY: clean
