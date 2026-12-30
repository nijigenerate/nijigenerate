void testDepthBoneNodePose() {
    using namespace nijigenerate::commands::depth::bone::detail;
    using nijigenerate::compat::RetainedString;
    using nijigenerate::ext::nodes::ExDepthRigRoot;
    using nijigenerate::ext::nodes::ngCreateDepthBone;
    using nicxlive::core::math::Vec3;
    const auto rig = ExDepthRigRoot::create();
    const auto same = [](Vec3 a, Vec3 b) {
        return near(a.x,b.x) && near(a.y,b.y) && near(a.z,b.z);
    };
    // The same +Z motion requires opposite local X rotations above and below
    // the pelvis. Neither rest roll nor a slanted rest axis changes Node TRS.
    for (float direction : {-1.0f, 1.0f}) {
        const Vec3 start{5, 10, -2}, joint{9, 10 + direction * 100, -2};
        const auto parent = ngCreateDepthBone(rig, RetainedString::fromStaticLiteral("origin"), start, joint, 0.31f);
        const auto child = ngCreateDepthBone(parent, RetainedString::fromStaticLiteral("joint"), joint, {9, 30, 5});
        parent->offsetTransform.rotation = {direction * 0.4f, -0.25f, 0.12f};
        parent->offsetTransform.translation = {3, 7, 1};
        parent->offsetTransform.scale = {0.9f, 1.1f};
        parent->transformChanged();
        child->offsetTransform.rotation = {-direction * 0.65f, 0.3f, 0.0f};
        child->transformChanged();
        const auto runtime = buildDepthRigRuntime(rig);
        const auto p = runtime.at(parent->getUUID());
        const auto c = runtime.at(child->getUUID());
        const auto node = targetToRootMatrix(rig, child);
        const auto pivot = transformPoint(node, {0, 0, 0});
        require(pivot.z > start.z && same(c->worldHead, pivot) && same(transformPoint(p->skinMatrix, joint), pivot),
            RetainedString::fromStaticLiteral("DepthBone skinning must carry a joint to its forward Node pivot"));
        const Vec3 sample{joint.x + 11, joint.y + 23, joint.z + 17};
        require(same(transformPoint(c->skinMatrix, sample), transformPoint(node, {11, 23, 17})),
            RetainedString::fromStaticLiteral("Skinning a point off the axis must use the live Node transform"));

        child->lockToRoot = true;
        child->localTransform.translation = joint;
        child->transformChanged();
        const auto fixed = buildDepthRigRuntime(rig).at(child->getUUID());
        require(fixed->parent && fixed->parent->source == parent,
            RetainedString::fromStaticLiteral("A planted joint must keep its parent for terminal weights"));
        require(same(fixed->worldHead, joint) && same(transformPoint(fixed->skinMatrix, joint), joint),
            RetainedString::fromStaticLiteral("A planted joint must stay at its root-relative position"));
    }

    // The material frame must follow the composed joint even when the face
    // grid deliberately ignores ancestor rotations. Use unrelated labels.
    const auto puppet=nijigenerate::ext::ExPuppet::create();
    const auto root=ExDepthRigRoot::create(puppet->root);
    const auto create=[](const auto& parent, Vec3 a, Vec3 b) {
        return ngCreateDepthBone(parent,RetainedString::fromStaticLiteral("joint"),a,b);
    };
    const auto trunk=create(root,{0,80,0},{0,10,6});
    const auto base=create(trunk,{0,10,6},{0,-18,6});
    const auto pivot=create(base,{0,-18,6},{0,-44,6});
    const auto left=create(trunk,{-32,10,0},{-32,70,0});
    const auto right=create(trunk,{32,10,0},{32,70,0});
    pivot->allowParentToTargets=false;
    const auto material=nicxlive::core::nodes::Node::create(puppet->root);
    material->localTransform.translation={0,-18,0};
    material->localTransform.update();
    const nijigenerate::ext::JointFalloff area(base->restHead,trunk->restHead,left->restHead,right->restHead);
    require(area.weight(0,-18)==1. && area.weight(0,80)==0. && area.weight(32,10)==0.,
        RetainedString::fromStaticLiteral("The joint field must stop at the chest and shoulders"));
    const nijigenerate::ext::JointAttachment link{root->getUUID(),pivot->getUUID(),material->getUUID()};
    nijigenerate::ext::ngBindJointAttachment(puppet,link);
    const auto count=material->preProcessFilters.size();
    nijigenerate::ext::ngRestoreJointAttachment(puppet);
    require(count==1 && material->preProcessFilters.size()==count,
        RetainedString::fromStaticLiteral("Restoring the same attachment must not stack callbacks"));
    for (const auto direction : {-1.f,0.f,1.f}) {
        trunk->offsetTransform.rotation={.32f*direction,-.41f*direction,.17f*direction};
        base->offsetTransform.rotation={-.16f*direction,0,.29f*direction};
        material->offsetTransform.translation={15*direction,5*direction,0};
        material->offsetTransform.rotation.z=.1f*direction;
        puppet->root->transformChanged();
        material->preProcessed=false;
        material->preProcess();
        const auto expected=buildDepthRigRuntime(root).at(pivot->getUUID())->worldHead;
        const auto actual=transformPoint(targetToRootMatrix(root,material),{0,0,0});
        require(near(actual.x,expected.x) && near(actual.y,expected.y) &&
            near(material->offsetTransform.rotation.z,.1f*direction),
            RetainedString::fromStaticLiteral("Mixed rotations must carry the origin without rotating the face twice"));
    }
}

void testDepthBoneHeadRestAxis() {
    using nijigenerate::commands::depth::bone::detail::buildDepthRigRuntime;
    using nijigenerate::commands::depth::bone::detail::transformPoint;
    using nijigenerate::compat::RetainedString;
    using nijigenerate::ext::nodes::ExDepthRigRoot;
    using nijigenerate::ext::nodes::ngCreateDepthBone;
    using nicxlive::core::math::Vec3;
    const auto root = ExDepthRigRoot::create();
    const auto neck = ngCreateDepthBone(root, RetainedString::fromStaticLiteral("support"),
        Vec3{10, 20, 5}, Vec3{10, 18, 5});
    const auto head = ngCreateDepthBone(neck, RetainedString::fromStaticLiteral("pivot"),
        Vec3{10, 18, -35}, Vec3{10, -82, -15});
    // A separately fitted neck pivot can be very close to the look pivot.
    head->localTransform.translation = {-1.5f, -2.5f, -40.0f};
    head->allowParentToTargets = false;
    head->localTransform.rotation.y = 0.7f;
    head->localTransform.update();
    head->transformChanged();
    const auto pose = [&] { return buildDepthRigRuntime(root).at(head->getUUID()); };
    const auto yaw = pose();
    require(near(yaw->restHead.x, 8.5f) && near(yaw->restHead.y, 17.5f) && near(yaw->restHead.z, -35.0f),
        RetainedString::fromStaticLiteral("Head must keep the fitted look pivot"));
    const Vec3 point{30, -20, 15};
    const auto turned = transformPoint(yaw->skinMatrix, point);
    require(!near(turned.x, point.x) && near(turned.y, point.y),
        RetainedString::fromStaticLiteral("Yaw about a vertical head axis must not move the face vertically"));

    head->restTail.x = 16.0f;
    const auto tilted = pose();
    require(near(tilted->restTail.x, 14.5f) && near(tilted->restTail.y, -82.5f) && near(tilted->restTail.z, -35.0f),
        RetainedString::fromStaticLiteral("Head must preserve the authored planar tilt at the fitted pivot"));

    const auto usesParent = [&] {
        const auto bone = pose();
        return near(bone->restTail.x, 7.0f) && near(bone->restTail.y, 15.0f) && near(bone->restTail.z, -35.0f);
    };
    head->restTail = head->restHead;
    require(usesParent(), RetainedString::fromStaticLiteral("A degenerate Head axis must retain the parent fallback"));
    head->boneId = RetainedString::fromStaticLiteral("Head");
    head->setName(head->boneId.toNullableString());
    head->restTail = {10, -82, -15};
    const auto named = pose();
    head->allowParentToTargets = true;
    require(usesParent(), RetainedString::fromStaticLiteral("An inheriting terminal must follow its parent"));
    head->allowParentToTargets = false;
    head->boneId = RetainedString::fromStaticLiteral("other");
    head->setName(head->boneId.toNullableString());
    const auto renamed = pose();
    require(near(named->restTail.y, -82.5f) && near(renamed->restTail.y, named->restTail.y),
        RetainedString::fromStaticLiteral("Renaming a terminal bone must preserve its authored axis"));
    const auto child = ngCreateDepthBone(head, RetainedString::fromStaticLiteral("tip"),
        Vec3{10, -82, -15}, Vec3{12, -90, -15});
    child->localTransform.translation = {20, 0, 5};
    child->localTransform.update();
    child->transformChanged();
    const auto connected = pose();
    require(near(connected->restTail.x, 28.5f) && near(connected->restTail.y, 17.5f),
        RetainedString::fromStaticLiteral("A connected bone must use the child pivot in the rest plane"));
}
