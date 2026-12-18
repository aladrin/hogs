# -*- mode: ruby -*-
# vi: set ft=ruby :

Vagrant.configure("2") do |config|
  config.vm.box = "bento/rockylinux-9"
  config.vm.box_check_update = false

  if Vagrant.has_plugin?("vagrant-hostmanager")
    config.hostmanager.enabled = false
  end

  config.vm.synced_folder ".", "/vagrant", disabled: true

  config.vm.define "hogs-lab" do |node|
    node.vm.hostname = "hogs-lab"
  end

  config.vm.provider :libvirt do |lv|
    lv.driver = "kvm"
    lv.qemu_use_session = false
    lv.storage_pool_name = "default"
    lv.management_network_name = "default"
    lv.cpus = 2
    lv.memory = 1536
    lv.graphics_type = "none"
  end

  config.vm.provision "shell",
    privileged: false,
    inline: "rm -rf /tmp/hogs-src && mkdir -p /tmp/hogs-src/include /tmp/hogs-src/kernel /tmp/hogs-src/daemon /tmp/hogs-src/bench /tmp/hogs-src/packaging /tmp/hogs-src/examples"

  %w[
    Makefile
    dkms.conf
    LICENSE
    README.md
    include/hogs_abi.h
    kernel/Kbuild
    kernel/hogs.c
    daemon/hogsd.c
    bench/oom-chaos-worker.c
    bench/test-oom-scenarios.sh
    bench/test-oom-chaos.sh
    packaging/hogsd.service
    packaging/hogs.spec
    packaging/bootstrap-vagrant.sh
    examples/slurm-epilog-hogs.sh
  ].each do |rel_path|
    config.vm.provision "file", source: rel_path, destination: "/tmp/hogs-src/#{rel_path}"
  end

  config.vm.provision "shell", path: "packaging/bootstrap-vagrant.sh"
end
