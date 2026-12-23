/* The driver itself, and what the test does to it from the inside. */
#include "backend_sx1262.cpp"

/* a MeshCore frequency that got into the settings without `rf mc` */
extern "C" void inside_mc_freq(float mhz)
{
    g_prof[PROF_MC].freq = mhz;
    lz_backend_set_networks(g_net_mt, g_net_mc);            /* tune to it */
}
