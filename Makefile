# make                               build phoned and every app
# make send-host PS5=<console ip>    send phoned to the console's ELF loader (port 9021)
# make send APP=<app> PS5=<ip>       send one app (apps/<app>)
# make release                       release/: FruitBasket.elf (phoned, with the FruitBasket app) + install-<app>.elf for the other apps
# make repo REPO=<dir>               add every app to a FruitBasket repo (a folder to publish)
APPS := $(notdir $(patsubst %/,%,$(dir $(wildcard apps/*/Makefile))))
PS5 ?=
APP ?=

all: host $(APPS)

host:
	$(MAKE) -C sdk

$(APPS):
	$(MAKE) -C apps/$@

send-host:
	$(MAKE) -C sdk send PS5=$(PS5)

send:
	@test -n "$(APP)" || { echo "set APP=<app>: $(APPS)"; exit 1; }
	$(MAKE) -C apps/$(APP) send PS5=$(PS5)

release: all
	mkdir -p release && cp sdk/build/phoned.elf release/FruitBasket.elf
	for a in $(filter-out fruitbasket $(NOT_SERVED),$(APPS)); do $(MAKE) -C apps/$$a release && cp apps/$$a/build/install-*.elf release/; done   # (FruitBasket: in phoned)

# Apps released on their own GitHub repos (FruityMusic, ps5-mvfg) come from their latest release: repo/mirrors.json.
# FruitBasket-repo's workflow adds those itself (hourly, or when a release asks); make repo adds them too.
# apps not served yet (built, not in the repo): mvfg_main, ps5-mvfg for Sword_PDF's main builds - waits for a main release with
# the code-caves fix (main builds crash next to FruitBasket without it). To serve it: drop it here, and point
# repo/mvfg_main.json at that release (MVFG_MAIN = --mirrors repo/mvfg_main.json)
NOT_SERVED := mvfg_main   # not in the repo or the release
MVFG_MAIN =
repo: $(APPS)
	@test -n "$(REPO)" || { echo "set REPO=<repo dir>"; exit 1; }
	$(MAKE) -C sdk   # phoned: the package "phoned" (repo/phoned.json)
	python3 sdk/tools/repo.py $(REPO) --mirrors repo/phoned.json --mirrors repo/mirrors.json $(MVFG_MAIN) $(if $(wildcard repo/local.json),--mirrors repo/local.json) $(addprefix apps/,$(filter-out $(NOT_SERVED),$(APPS)))

clean:
	$(MAKE) -C sdk clean
	for a in $(APPS); do $(MAKE) -C apps/$$a clean; done
	rm -rf release

.PHONY: all host $(APPS) send-host send release repo clean
