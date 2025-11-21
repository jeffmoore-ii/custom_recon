CXX := g++
CXXFLAGS := -std=c++17 -O2 -pthread

SRC := /home/cheeto/dev_c/network_sweep.cpp
OUT := /home/cheeto/dev_c/network_sweep

all: $(OUT)

$(OUT): $(SRC)
	$(CXX) $(CXXFLAGS) $(SRC) -o $(OUT)

clean:
	rm -f $(OUT)