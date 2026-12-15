"""Check LV preflight and completion against every histogram selector."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class HistogramRoute(unittest.TestCase):
    def test_routes(self):
        src = (Path(__file__).resolve().parents[1] / "qemu/nikon-z9-pixels.h").read_text()
        start = src.index("unsigned histogram_source=")
        check = src[start:src.index("WlMainPlan main_plan", start)]
        end = src.index("raw_histogram_complete(s,histogram_source);", start)
        finish = src[src.rindex("if (", start, end):src.index("}", end)+1]
        code = """
#include <stdbool.h>
#include <assert.h>
typedef struct {
    unsigned engine1542_config[15][5], engine1542_pending[15];
    unsigned raw_pipeline_rejects, frames, completions, source;
} State;
static void raw_histogram_complete(State *s, unsigned source) {
    assert(source < 3);
    s->completions++;
    s->source = source;
}
static void frame(State *s) {
""" + check + """
    s->frames++;
""" + finish + """
}
int main(void) {
    for (unsigned on=0; on<2; ++on) for (unsigned sel=0; sel<16; ++sel) {
        State s = {0};
        s.engine1542_config[14][0] = on;
        s.engine1542_config[14][1] = sel << 4;
        s.engine1542_pending[14] = 4;
        frame(&s);
        bool accept = !on || sel < 3 || sel == 14;
        bool publish = on && sel < 3;
        assert(s.frames == accept && s.raw_pipeline_rejects == !accept);
        assert(s.completions == publish && (!publish || s.source == sel));
        assert(s.engine1542_pending[14] == (4u | publish));
    }
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "route"
            subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Werror",
                            *os.getenv("CFLAGS", "").split(), "-x", "c", "-", "-o", str(exe)],
                           input=code, text=True, check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
