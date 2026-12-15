# Build the example target against this folder's include/ and lib/.
#   source ~/qnx800/qnxsdp-env.sh && make
CC     = qcc
CFLAGS = -Vgcc_ntoaarch64le -O2 -Wall -Wextra -I../include
LDLIBS = -L../lib -lracetrack-marker

pair: pair.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f pair
