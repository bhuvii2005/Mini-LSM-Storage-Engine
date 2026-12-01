#include "minilsm/status.h"

#include <gtest/gtest.h>

namespace minilsm {

TEST(StatusTest, OKStatus) {
  Status s = Status::OK();
  EXPECT_TRUE(s.ok());
  EXPECT_FALSE(s.IsNotFound());
  EXPECT_FALSE(s.IsCorruption());
  EXPECT_FALSE(s.IsIOError());
  EXPECT_FALSE(s.IsInvalidArgument());
  EXPECT_EQ(s.code(), Status::Code::kOk);
  EXPECT_EQ(s.message(), "");
  EXPECT_EQ(s.ToString(), "OK");
}

TEST(StatusTest, NotFoundStatus) {
  Status s = Status::NotFound("key does not exist");
  EXPECT_FALSE(s.ok());
  EXPECT_TRUE(s.IsNotFound());
  EXPECT_EQ(s.code(), Status::Code::kNotFound);
  EXPECT_EQ(s.message(), "key does not exist");
  EXPECT_EQ(s.ToString(), "NotFound: key does not exist");
}

TEST(StatusTest, CorruptionStatus) {
  Status s = Status::Corruption("bad block checksum");
  EXPECT_FALSE(s.ok());
  EXPECT_TRUE(s.IsCorruption());
  EXPECT_EQ(s.code(), Status::Code::kCorruption);
  EXPECT_EQ(s.ToString(), "Corruption: bad block checksum");
}

TEST(StatusTest, IOErrorStatus) {
  Status s = Status::IOError("disk full");
  EXPECT_FALSE(s.ok());
  EXPECT_TRUE(s.IsIOError());
  EXPECT_EQ(s.code(), Status::Code::kIOError);
  EXPECT_EQ(s.ToString(), "IOError: disk full");
}

TEST(StatusTest, InvalidArgumentStatus) {
  Status s = Status::InvalidArgument("empty key");
  EXPECT_FALSE(s.ok());
  EXPECT_TRUE(s.IsInvalidArgument());
  EXPECT_EQ(s.code(), Status::Code::kInvalidArgument);
  EXPECT_EQ(s.ToString(), "InvalidArgument: empty key");
}

TEST(StatusTest, CopyAndMove) {
  Status original = Status::Corruption("corrupt file");
  Status copied = original;
  EXPECT_EQ(copied, original);

  Status moved = std::move(copied);
  EXPECT_EQ(moved, original);
}

TEST(StatusTest, EqualityOperator) {
  EXPECT_EQ(Status::OK(), Status::OK());
  EXPECT_EQ(Status::NotFound("missing"), Status::NotFound("missing"));
  EXPECT_NE(Status::NotFound("missing1"), Status::NotFound("missing2"));
  EXPECT_NE(Status::OK(), Status::NotFound());
}

}  // namespace minilsm
