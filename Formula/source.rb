class Source < Formula
  desc "Fast pure-C23 Git engine and copy-on-write worktrees for coding agents"
  homepage "https://source.arcadia.is"
  url "https://github.com/arcadia-eng/source/releases/download/v0.4.0/source-0.4.0.tar.gz"
  sha256 "fbd898b0df2b8745a3b7ff40f458b309f293de997112cdbb6e68037ecfb6d0ee"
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
