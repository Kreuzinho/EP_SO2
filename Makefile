CC      = gcc
CFLAGS  = -Wall -Werror -pthread -std=c11 -O
TARGET  = eachunks17071082
SRC     = eachunks17071082.c

.PHONY: all test bench clean

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(SRC) -o $(TARGET)

test: $(TARGET)
	python3 scripts/validar_testes.py --binary ./$(TARGET)

bench: $(TARGET)
	python3 scripts/benchmark.py --binary ./$(TARGET)

clean:
	rm -f $(TARGET) saida_*.eachunk *.tmp.eachunk
