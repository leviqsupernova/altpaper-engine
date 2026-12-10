#pragma once

// Takes this process, and those it starts from now on, off the network for
// good: no new internet socket, those already open are cut, and no host name is
// looked up (that would reach the network through the system's resolver).
// Local (AF_UNIX) sockets keep working.  False if that could not be done, in
// which case nothing private may be given to what must not talk.
bool cutOffNetwork();

// True once cutOffNetwork() has been called, whether or not it succeeded.
bool networkRefused();
