ifeq ($(origin CXX), default)
CXX := aarch64-linux-gnu-g++
endif
CXXFLAGS ?= -O2 -Wall -Wextra -I/usr/include/SDL2
LDFLAGS  ?= -L./sysroot/lib -lSDL2 -lSDL2_ttf -Wl,--allow-shlib-undefined

TARGET := rgds-flipnote
SRC    := main.cpp

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRC)
	$(CXX) $(CXXFLAGS) $(SRC) -o $(TARGET) $(LDFLAGS)

clean:
	rm -f $(TARGET)
