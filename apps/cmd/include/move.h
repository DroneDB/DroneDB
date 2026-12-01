/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#ifndef MOVE_CMD_H
#define MOVE_CMD_H

#include "command.h"

namespace cmd
{

  class Move : public Command
  {
  public:
    Move() {}

    virtual int run(cxxopts::ParseResult &opts) override;
    virtual void setOptions(cxxopts::Options &opts) override;
    virtual std::string description() override;
  };

}

#endif // MOVE_CMD_H
