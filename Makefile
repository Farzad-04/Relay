CXX ?= c++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wpedantic
LDFLAGS ?=
TARGET := out/http_server
SOURCE := src/http_server.cpp

.PHONY: all clean test

all: $(TARGET)

$(TARGET): $(SOURCE)
	mkdir -p out
	$(CXX) $(CXXFLAGS) -pthread $(SOURCE) -o $(TARGET) $(LDFLAGS)

test: $(TARGET)
	python3 -m unittest discover -s tests -v

clean:
	rm -f $(TARGET)
