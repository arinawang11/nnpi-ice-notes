CC ?= gcc
CFLAGS ?= -O2 -static -Wall

BINS = delphi_blob_table delphi_4ice_peak nnpi_4ice_engine nnpi_4ice_mlp_demo

all: $(BINS)

delphi_blob_table: delphi_blob_table.c
	$(CC) $(CFLAGS) -o $@ $<

delphi_4ice_peak: delphi_4ice_peak.c
	$(CC) $(CFLAGS) -o $@ $<

nnpi_4ice_engine: nnpi_4ice_engine.c
	$(CC) $(CFLAGS) -o $@ $< -lm

nnpi_4ice_mlp_demo: nnpi_4ice_mlp_demo.c
	$(CC) $(CFLAGS) -o $@ $< -lm

clean:
	rm -f $(BINS)

.PHONY: all clean
