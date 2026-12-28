class Bhv < Formula
  desc "Clean-room Type-1 / Type-2 Cross-Platform Hypervisor for Apple Silicon & Linux"
  homepage "https://github.com/bcroner/BriansHypervisor"
  url "https://github.com"
  version "1.0.1"
  sha256 "8214c9f563ace1fa1362d7c7f4f0b51fe208f7cc202ca127d6f2a3d568d7459e"
  license "AGPL-3.0-or-later"
  head "https://github.com", branch: "main"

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
