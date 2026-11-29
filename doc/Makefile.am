SUBDIRS =
BUILT_SOURCES =

dist_html_DATA =

dist_man_MANS = zu.1 rzu.1
html_pages = zu.1.html rzu.1.html

if USE_NANORC
dist_man_MANS += zurc.5
html_pages += zurc.5.html
endif

zu.1.html: zu.1
	groff -t -mandoc -Thtml < $? > $@
zurc.5.html: zurc.5
	groff -t -mandoc -Thtml < $? > $@
rzu.1.html: rzu.1
	groff -t -mandoc -Thtml < $? > $@

if GROFF_HTML
BUILT_SOURCES += $(html_pages)
dist_html_DATA += $(html_pages)
endif

info_TEXINFOS = zu.texi

BUILT_SOURCES += zu.html
dist_html_DATA += zu.html

AM_MAKEINFOHTMLFLAGS = --no-split -c HEADERS=0

EXTRA_DIST = $(BUILT_SOURCES) $(info_TEXINFOS)
