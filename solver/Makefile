CXX ?= c++
CXXFLAGS ?= -O2
CPPFLAGS += -DTURBOFIRE_RANGE_DIR='"$(abspath ranges)"' -DTURBOFIRE_DB='"$(abspath ../processes.sqlite3)"'
CORE = build/solver.o build/hands.o build/evaluator.o build/omp/HandEvaluator.o build/chance.o build/parallel.o
CLI = build/cli.o build/registry.o
.PHONY: all check clean
all: build/turbofire
	./build/turbofire init

build/turbofire: $(CORE) $(CLI)
	$(CXX) $(LDFLAGS) $^ -pthread -lsqlite3 -o $@

build/test_chance: $(CORE) build/test_chance.o
	$(CXX) $(LDFLAGS) $^ -pthread -o $@

build/%.o: %.cpp Makefile
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -pthread -MMD -MP -c $< -o $@

-include $(CORE:.o=.d) $(CLI:.o=.d) build/test_chance.d

check: build/test_chance build/turbofire
	./build/test_chance
	python3 test_cli.py
	python3 test_worker.py

clean:
	rm -rf build
