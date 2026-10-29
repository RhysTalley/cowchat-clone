
PHONY += default
default: help

PHONY += skel-repo
TARGS += skel-repo
skel-repo: skel git-clean
	@if test -z "$(DEST)"; then echo "DEST not defined"; exit 1; fi
	rsync -av skel/ "$(DEST)"

PHONY += skel-solutions
TARGS += skel-solutions
skel-solutions: sol git-clean
	@if test -z "$(DEST)"; then echo "DEST not defined"; exit 1; fi
	rsync -av sol/ "$(DEST)"

PHONY += git-clean
TARGS += git-clean
git-clean:
	git clean -i -d -x skel/ sol/

PHONY += help
TARGS += help
help:
	@echo "make targets: $(TARGS)"

.PHONY: $(PHONY)
