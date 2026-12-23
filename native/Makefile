PREFIX ?= /usr
LIB = $(PREFIX)/lib/$(shell gcc -dumpmachine)
CPPFLAGS = -I$(PREFIX)/include -I$(PREFIX)/include/postgresql -I$(PREFIX)/include/$(shell gcc -dumpmachine) -I$(PREFIX)/include/libxml2 -DCPPHTTPLIB_OPENSSL_SUPPORT -DCPPHTTPLIB_ZLIB_SUPPORT -DCPPHTTPLIB_BROTLI_SUPPORT
CXXFLAGS ?= -O3 -march=native -Wall -Wextra -std=c++17
server: app/*.blood app/libtracker_io.so
	cd app && blood check && blood lint && blood build -o ../server
app/libtracker_io.so: server.cpp *.hpp librevo.so
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -fPIC -shared server.cpp -Wl,-soname,'$$ORIGIN/app/libtracker_io.so' -o $@ -L. -lrevo -Wl,-rpath,'$$ORIGIN/..:$(LIB)' -L$(LIB) -lcpp-httplib -l:libcurl.so.4 -l:libxml2.so.2 -lpq -l:libicui18n.so.74 -l:libicuuc.so.74 -pthread
librevo.so: *.blood
	blood build native --emit cdylib --emit-header revo.h -o librevo.so
test: server
	blood test --release
	cd app && blood test --engine vm
	python3 integration.py
