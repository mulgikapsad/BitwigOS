# BitwigOS — сборка компонентов (xwm, xpanel, xfiles)
#
# Запуск:  make            # собрать все .deb
#          make xpanel     # собрать один компонент
#          make clean      # удалить артефакты сборки

COMPONENTS := xpanel xfiles

.PHONY: all clean $(COMPONENTS)

all: $(COMPONENTS)

$(COMPONENTS):
	@echo "==> building $@"
	@cd components/$@ && bash build-deb.sh
	@rm -f components/$@/$@

clean:
	@rm -f components/*/*.deb components/*/xwm components/*/xpanel components/*/xfiles
	@echo "cleaned"