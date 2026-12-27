class Source < Formula
  desc "Fast pure-C23 Git engine and copy-on-write worktrees for coding agents"
  homepage "https://source.arcadia.is"
  url "https://github.com/arcadia-eng/source/releases/download/v0.5.0/source-0.5.0.tar.gz"
  sha256 "f100df58e8ff566eb3c87d05c1bfde63358c9f6d9f1923c7851276cc6d8a9234"
  license "MIT"
  head "https://github.com/arcadia-eng/source.git", branch: "main"

  def install
    system "make", "install", "PREFIX=#{prefix}"
  end

  test do
    report = JSON.parse(shell_output("#{bin}/src doctor --json"))
    assert_match(/\A\d+\.\d+\.\d+/, report.fetch("version"))
    assert_equal "src #{report.fetch("version")}", shell_output("#{bin}/src --version").strip
    assert_includes [true, false], report.fetch("cow_supported")
  end
end
