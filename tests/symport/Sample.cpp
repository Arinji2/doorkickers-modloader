// Two builds of one small DLL for symporttest, like a game update: SAMPLE_V2 inserts a function, a global and a class
// member, changes one function and removes another. Exports keep everything alive and give the test the true
// addresses in each build; symport itself never looks at exports.
#include <cstdint>

#define SAMPLE_EXPORT extern "C" __declspec(dllexport)
#define SAMPLE_NOINLINE __declspec(noinline)

struct Widget {
    int a;
#ifdef SAMPLE_V2
    int inserted; // moves b and c by 4
#endif
    int b;
    int c;

    SAMPLE_NOINLINE int Sum() const;
    SAMPLE_NOINLINE void Bump(int by);
};

// v2 inserts two ints after head. Read and Set show mid moved (4 -> 12); no method of Gadget's touches tail, which
// sits too far past mid for that evidence to reach (40 -> 48): the port drops it, and a fixes line brings it back
struct Gadget {
    int head;
#ifdef SAMPLE_V2
    int inserted[2];
#endif
    int mid;
    int pad[8];
    int tail;

    SAMPLE_NOINLINE int Read() const;
    SAMPLE_NOINLINE void Set(int v);
};

int Gadget::Read() const
{
    return head * 3 + mid * 5;
}

void Gadget::Set(int v)
{
    head = v;
    mid = v * 2;
}

SAMPLE_EXPORT SAMPLE_NOINLINE int SampleGadget(Gadget* g, int v)
{
    g->Set(v);
    return g->Read() + g->tail;
}

SAMPLE_EXPORT int g_sampleCounter = 1;
#ifdef SAMPLE_V2
SAMPLE_EXPORT int g_sampleInserted[16] = {7};
#endif
SAMPLE_EXPORT int g_sampleTable[32] = {3, 1, 4, 1, 5, 9, 2, 6};

int Widget::Sum() const
{
    return a * 3 + b * 5 + c * 7;
}

void Widget::Bump(int by)
{
    b += by;
    c -= by * 2;
    if (c < 0) {
        c = -c;
    }
}

SAMPLE_EXPORT SAMPLE_NOINLINE int SampleSame(int x)
{
    int total = 0;
    for (int i = 0; i < 32; ++i) {
        total += g_sampleTable[i] * (x + i);
    }
    return total ^ g_sampleCounter;
}

#ifdef SAMPLE_V2
SAMPLE_EXPORT SAMPLE_NOINLINE int SampleNew(int x)
{
    return g_sampleInserted[x & 15] + SampleSame(x + 1);
}
#endif

SAMPLE_EXPORT SAMPLE_NOINLINE int SampleChanged(int x)
{
    int r = SampleSame(x) + g_sampleTable[x & 31];
#ifdef SAMPLE_V2
    r = r * 3 - g_sampleCounter; // the update's change
#endif
    ++g_sampleCounter;
    return r;
}

#ifndef SAMPLE_V2
SAMPLE_EXPORT SAMPLE_NOINLINE int SampleRemoved(int x)
{
    return SampleChanged(x) * 17 + g_sampleTable[(x * 7) & 31];
}
#endif

SAMPLE_EXPORT SAMPLE_NOINLINE int SampleWidget(Widget* w, int by)
{
    w->Bump(by);
    return w->Sum() + SampleChanged(by);
}
