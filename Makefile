# Top-level build: C code and LaTeX reports for every project.
#
#   make                build every C project (<project>/code)
#   make tools          build 00_common/code/build/tools/summarize
#   make reports        all reports, draft mode (rubric boxes and data placeholders visible)
#   make simd | memory | ssd | a1 | a2 | a3 | a4 | tracka
#   make final-tracka   the four Track A reports in final mode
#   make final          all reports in final mode (rubric boxes hidden; warns on TODO,
#                       unmeasured \tbd values and missing data)
#   make watch-simd     rebuild a report on every save (also watch-memory, watch-ssd)
#   make clean
#
# Each project's code also builds on its own:  make -C <project>/code
# Each PDF is copied to <project>/latex/<project>.pdf.

ifneq ($(wildcard /Library/TeX/texbin),)
export PATH := /Library/TeX/texbin:$(PATH)
endif

CC       ?= cc
LATEXMK  ?= latexmk
COMMON_CODE := 00_common/code
CFLAGS   := -std=gnu11 -O2 -g -Wall -Wextra -I$(COMMON_CODE)/include
COMMON   := $(wildcard $(COMMON_CODE)/src/*.c)
HEADERS  := $(wildcard $(COMMON_CODE)/include/*.h)

simd     := 01_SIMD_Advantage_Profiling
memory   := 02_Cache_and_Memory_Performance_Profiling
ssd      := 03_SSD_Performance_Profiling
a1       := 05_A1_OS_CPU_Feature_Exploration
a2       := 06_A2_Dense_vs_Sparse_Matrix_Multiplication
a3       := 07_A3_Approximate_Membership_Filters
a4       := 08_A4_Concurrent_Data_Structures
CLASSWIDE := $(simd) $(memory) $(ssd)
TRACKA   := $(a1) $(a2) $(a3) $(a4)
PROJECTS := $(CLASSWIDE) $(TRACKA)

.PHONY: all code tools reports final final-tracka clean simd memory ssd a1 a2 a3 a4 tracka $(PROJECTS)

all: code

code:
	@for p in $(PROJECTS); do $(MAKE) -C $$p/code CC=$(CC) || exit 1; done

tools: $(COMMON_CODE)/build/tools/summarize

$(COMMON_CODE)/build/tools/summarize: $(COMMON_CODE)/tools/summarize.c $(COMMON) $(HEADERS)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(COMMON_CODE)/tools/summarize.c $(COMMON) -o $@ -lm

reports: $(PROJECTS)
simd: $(simd)
memory: $(memory)
ssd: $(ssd)
a1: $(a1)
a2: $(a2)
a3: $(a3)
a4: $(a4)
tracka: $(TRACKA)

$(PROJECTS):
	cd $@/latex && $(LATEXMK) main.tex
	cp $@/latex/build/main.pdf $@/latex/$@.pdf

final-tracka:
	@for p in $(TRACKA); do \
	  (cd $$p/latex && $(LATEXMK) -g -usepretex='\def\acsfinal{}' main.tex) || exit 1; \
	  cp $$p/latex/build/main.pdf $$p/latex/$$p.pdf; \
	done
	@grep -H "Package acs Warning" $(addsuffix /latex/build/main.log,$(TRACKA)) \
	  || echo "No TODOs, unmeasured values or missing data files."

final:
	@for p in $(PROJECTS); do \
	  (cd $$p/latex && $(LATEXMK) -g -usepretex='\def\acsfinal{}' main.tex) || exit 1; \
	  cp $$p/latex/build/main.pdf $$p/latex/$$p.pdf; \
	done
	@grep -H "Package acs Warning" $(addsuffix /latex/build/main.log,$(PROJECTS)) \
	  || echo "No TODOs, unmeasured values or missing data files."

watch-%:
	cd $($*)/latex && $(LATEXMK) -pvc main.tex

clean:
	rm -rf $(COMMON_CODE)/build
	@for p in $(PROJECTS); do \
	  $(MAKE) -C $$p/code clean; \
	  (cd $$p/latex && $(LATEXMK) -C main.tex >/dev/null); rm -rf $$p/latex/build; \
	done
