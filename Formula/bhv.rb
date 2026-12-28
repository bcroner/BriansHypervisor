class Bhv < Formula
  desc "Clean-room Type-1 / Type-2 Cross-Platform Hypervisor for Apple Silicon & Linux"
  homepage "https://github.com/bcroner/BriansHypervisor"
  url "https://github.com"
  version "1.0.1"
  sha256 "425711879c29ace769eceb5cd4cbd9b050902f84e673480f5dc5341e49455d12"
  license "AGPL-3.0-or-later"
  head "https://github.com/bcroner/BriansHypervisor.git", branch: "main"

  depends_on "cmake" => :build
  depends_on :macos

  def install
    system "cmake", "-B", "build", "-DCMAKE_BUILD_TYPE=Release", *std_cmake_args
    system "cmake", "--build", "build", "-j"
    bin.install "build/bhv"
    prefix.install "entitlements.plist", "Info.plist", "README.md", "LICENSE"
    pkgshare.install "examples"
  end

  def caveats
    <<~EOS
      To grant Hypervisor.framework access on Apple Silicon, codesign the installed binary:
        codesign --entitlements #{prefix}/entitlements.plist --force -s - #{bin}/bhv
    EOS
  end

  test do
    assert_match "BriansHypervisor", shell_output("#{bin}/bhv --help")
  end
end
